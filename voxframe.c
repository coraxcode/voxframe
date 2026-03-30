/*
 * voxframe.c
 *
 * Professional single-file Linux/X11 avatar overlay for i3wm + picom.
 *
 * Shows a PNG or animated-GIF avatar that reacts to microphone input:
 *   idle  -> talk  -> shout  (based on RMS / peak thresholds)
 * Two image banks can be switched at runtime; shout images are global.
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -pedantic -std=c11 voxframe.c -o voxframe \
 *       -lX11 -lXext -lpng -lgif -lpulse-simple -lpulse -lncurses -lm -lpthread
 *
 * Requires: libx11, libxext, libpng, giflib, pulseaudio (simple API),
 *           ncurses, pthreads.
 */

#define _POSIX_C_SOURCE 200809L

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/shape.h>
#include <curses.h>
#include <gif_lib.h>
#include <math.h>
#include <png.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/*  Constants                                                          */
/* ------------------------------------------------------------------ */

#define APP_NAME "voxframe"

#define MAX_BANKS            2
#define MAX_MEDIA_PER_GROUP  3
#define MAX_MIC_DEVICES      64
#define MAX_PATH_LEN         1024

#define DEFAULT_BOX_SIZE     500
#define DEFAULT_THRESHOLD    0.018
#define DEFAULT_RETURN_SPEED 2

#define AUDIO_RATE           16000
#define AUDIO_CHANNELS       1
#define AUDIO_FRAME_SAMPLES  128
#define AUDIO_ATTACK_FRAMES  1

#define DRAG_HANDLE_SIZE     18
#define WINDOW_MARGIN        20
#define LOOP_SLEEP_NS        5000000L   /* ~5 ms */

#define DEFAULT_TALK_ALT_CHANCE 25

/* ------------------------------------------------------------------ */
/*  Types                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t    *pixels;      /* 0xAARRGGBB per pixel */
    unsigned int delay_ms;
} RawFrame;

typedef struct {
    int          frame_count;
    unsigned int width;
    unsigned int height;
    RawFrame    *frames;
    char         path[MAX_PATH_LEN];
} RawMedia;

typedef struct {
    int          frame_count;
    int          box_size;
    uint32_t   **frames;      /* each: box_size * box_size pixels */
    unsigned int *delays_ms;
    char         path[MAX_PATH_LEN];
} PreparedMedia;

typedef struct {
    PreparedMedia items[MAX_MEDIA_PER_GROUP];
    int           count;
} MediaGroup;

typedef struct {
    MediaGroup idle;
    MediaGroup talk;
    bool       ready;
} Bank;

typedef struct {
    Display   *dpy;
    int        screen;
    Window     root;
    Window     win;
    GC         gc;
    Visual    *visual;
    int        depth;
    Colormap   colormap;
    Atom       wm_delete;
    int        screen_w;
    int        screen_h;
    int        box_size;
    bool       shape_available;
    int        win_x;
    int        win_y;
    bool       dragging;
    int        drag_start_root_x;
    int        drag_start_root_y;
    int        drag_start_win_x;
    int        drag_start_win_y;
} X11State;

typedef enum {
    AVATAR_IDLE  = 0,
    AVATAR_TALK  = 1,
    AVATAR_SHOUT = 2
} AvatarState;

typedef struct {
    char name[512];
    char extra[512];
} MicDevice;

typedef struct {
    int    box_size;
    char  *device_name;
    double threshold;
    double shout_threshold;
    int    return_speed;
    bool   interactive_mic_select;

    Bank       banks[MAX_BANKS];
    int        bank_count;
    MediaGroup shout;
} Config;

typedef struct {
    char *bank1_paths[3];
    int   bank1_count;
    char *shout_paths[2];
    int   shout_count;
    char *bank2_paths[2];
    int   bank2_count;
} ParsedPaths;

typedef struct {
    Config      cfg;
    ParsedPaths parsed;
    X11State    x11;

    pthread_t          audio_thread;
    pthread_mutex_t    lock;
    bool               mutex_inited;
    bool               audio_thread_started;
    volatile sig_atomic_t running;

    int          active_bank;
    AvatarState  state;
    AvatarState  prev_state;
    unsigned int below_counter;
    unsigned int release_frames;

    int active_talk_variant;
    int active_shout_variant;

    int      anim_frame_index;
    uint64_t next_frame_deadline_ms;
    bool     redraw_needed;

    double        current_level;
    double        peak_level;
    unsigned long frames_seen;

    char status[256];
} App;

static App g_app;

/* ------------------------------------------------------------------ */
/*  Utility helpers                                                    */
/* ------------------------------------------------------------------ */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL +
           (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static unsigned int compute_release_frames_from_speed(int speed)
{
    speed = clamp_int(speed, 0, 10);
    static const unsigned int table[11] = {
        0, 1, 2, 3, 4, 5, 6, 8, 10, 12, 14
    };
    return table[speed];
}

static void set_status(App *app, const char *msg)
{
    pthread_mutex_lock(&app->lock);
    snprintf(app->status, sizeof(app->status), "%s", msg ? msg : "");
    pthread_mutex_unlock(&app->lock);
}

static int parse_size(const char *s)
{
    if (!s || !*s) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    /* accept optional "px" suffix */
    if (end && strcmp(end, "px") == 0)
        ;
    else if (end && *end != '\0')
        return -1;
    if (v < 32 || v > 4096) return -1;
    return (int)v;
}

static bool is_option_token(const char *s)
{
    return s && s[0] == '-' && s[1] != '\0';
}

static bool has_suffix_ci(const char *s, const char *suffix)
{
    if (!s || !suffix) return false;
    size_t ls = strlen(s), lf = strlen(suffix);
    if (lf > ls) return false;
    return strcasecmp(s + (ls - lf), suffix) == 0;
}

/* ------------------------------------------------------------------ */
/*  Resource cleanup helpers                                           */
/* ------------------------------------------------------------------ */

static void free_raw_media(RawMedia *m)
{
    if (!m) return;
    if (m->frames) {
        for (int i = 0; i < m->frame_count; ++i)
            free(m->frames[i].pixels);
    }
    free(m->frames);
    memset(m, 0, sizeof(*m));
}

static void free_prepared_media(PreparedMedia *m)
{
    if (!m) return;
    if (m->frames) {
        for (int i = 0; i < m->frame_count; ++i)
            free(m->frames[i]);
    }
    free(m->frames);
    free(m->delays_ms);
    memset(m, 0, sizeof(*m));
}

static void free_media_group(MediaGroup *g)
{
    if (!g) return;
    for (int i = 0; i < g->count; ++i)
        free_prepared_media(&g->items[i]);
    memset(g, 0, sizeof(*g));
}

static void free_bank(Bank *b)
{
    free_media_group(&b->idle);
    free_media_group(&b->talk);
    b->ready = false;
}

/* ------------------------------------------------------------------ */
/*  Media type sniffing                                                */
/* ------------------------------------------------------------------ */

static bool sniff_media_type(const char *path, bool *is_png, bool *is_gif)
{
    *is_png = false;
    *is_gif = false;

    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    unsigned char hdr[8] = {0};
    size_t n = fread(hdr, 1, sizeof(hdr), fp);
    fclose(fp);

    if (n >= 8 &&
        hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47 &&
        hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A) {
        *is_png = true;
        return true;
    }

    if (n >= 6 &&
        hdr[0] == 'G' && hdr[1] == 'I' && hdr[2] == 'F' &&
        hdr[3] == '8' && (hdr[4] == '7' || hdr[4] == '9') && hdr[5] == 'a') {
        *is_gif = true;
        return true;
    }

    /* fall back to extension */
    if (has_suffix_ci(path, ".png")) { *is_png = true; return true; }
    if (has_suffix_ci(path, ".gif")) { *is_gif = true; return true; }
    return false;
}

/* ------------------------------------------------------------------ */
/*  PNG loader                                                         */
/* ------------------------------------------------------------------ */

static bool load_png_media(const char *path, RawMedia *out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Cannot open PNG: %s\n", path);
        return false;
    }

    png_structp png = png_create_read_struct(
        PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return false; }

    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        fclose(fp);
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    png_uint_32 w, h;
    int bit_depth, color_type;
    int interlace_method, compression_method, filter_method;
    png_get_IHDR(png, info, &w, &h, &bit_depth, &color_type,
                 &interlace_method, &compression_method, &filter_method);

    /* normalize every source format to RGBA 8-bit */
    if (bit_depth == 16)
        png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB  ||
        color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    png_size_t rowbytes = png_get_rowbytes(png, info);
    png_bytep *rows = calloc(h, sizeof(*rows));
    png_bytep   raw = malloc(rowbytes * h);
    uint32_t  *rgba = calloc((size_t)w * (size_t)h, sizeof(*rgba));
    if (!rows || !raw || !rgba) {
        free(rows); free(raw); free(rgba);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }

    for (png_uint_32 y = 0; y < h; ++y)
        rows[y] = raw + (size_t)y * rowbytes;

    png_read_image(png, rows);
    png_read_end(png, NULL);

    /* convert row-major RGBA bytes into 0xAARRGGBB uint32 */
    for (png_uint_32 y = 0; y < h; ++y) {
        png_bytep row = rows[y];
        for (png_uint_32 x = 0; x < w; ++x) {
            png_bytep px = &row[x * 4];
            uint8_t r = px[0], g = px[1], b = px[2], a = px[3];
            rgba[(size_t)y * (size_t)w + (size_t)x] =
                ((uint32_t)a << 24) | ((uint32_t)r << 16) |
                ((uint32_t)g << 8)  |  (uint32_t)b;
        }
    }

    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    free(rows);
    free(raw);

    memset(out, 0, sizeof(*out));
    out->frame_count = 1;
    out->width       = (unsigned int)w;
    out->height      = (unsigned int)h;
    out->frames      = calloc(1, sizeof(RawFrame));
    if (!out->frames) { free(rgba); return false; }
    out->frames[0].pixels   = rgba;
    out->frames[0].delay_ms = 100;
    snprintf(out->path, sizeof(out->path), "%s", path);
    return true;
}

/* ------------------------------------------------------------------ */
/*  GIF loader                                                         */
/* ------------------------------------------------------------------ */

static uint32_t gif_color_to_rgba(const GifColorType *c, uint8_t a)
{
    return ((uint32_t)a << 24) |
           ((uint32_t)c->Red   << 16) |
           ((uint32_t)c->Green <<  8) |
            (uint32_t)c->Blue;
}

static void blend_gif_frame(uint32_t *dst_canvas,
                            const SavedImage *img,
                            const ColorMapObject *cmap,
                            int canvas_w, int canvas_h,
                            int transparent_index)
{
    int left = img->ImageDesc.Left;
    int top  = img->ImageDesc.Top;
    int w    = img->ImageDesc.Width;
    int h    = img->ImageDesc.Height;
    if (!cmap) return;

    const GifByteType *src = img->RasterBits;
    for (int y = 0; y < h; ++y) {
        int cy = top + y;
        if (cy < 0 || cy >= canvas_h) continue;
        for (int x = 0; x < w; ++x) {
            int cx = left + x;
            if (cx < 0 || cx >= canvas_w) continue;
            int idx = src[y * w + x];
            if (idx == transparent_index) continue;
            if (idx < 0 || idx >= cmap->ColorCount) continue;
            dst_canvas[(size_t)cy * (size_t)canvas_w + (size_t)cx] =
                gif_color_to_rgba(&cmap->Colors[idx], 255);
        }
    }
}

static void clear_gif_rect(uint32_t *canvas, int canvas_w, int canvas_h,
                           int left, int top, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        int cy = top + y;
        if (cy < 0 || cy >= canvas_h) continue;
        for (int x = 0; x < w; ++x) {
            int cx = left + x;
            if (cx < 0 || cx >= canvas_w) continue;
            canvas[(size_t)cy * (size_t)canvas_w + (size_t)cx] = 0x00000000;
        }
    }
}

static bool load_gif_media(const char *path, RawMedia *out)
{
    int error = 0;
    GifFileType *gif = DGifOpenFileName(path, &error);
    if (!gif) {
        fprintf(stderr, "Cannot open GIF: %s\n", path);
        return false;
    }
    if (DGifSlurp(gif) == GIF_ERROR) {
        DGifCloseFile(gif, &error);
        fprintf(stderr, "Cannot decode GIF: %s\n", path);
        return false;
    }

    int canvas_w = gif->SWidth;
    int canvas_h = gif->SHeight;
    if (canvas_w <= 0 || canvas_h <= 0 || gif->ImageCount <= 0) {
        DGifCloseFile(gif, &error);
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->frame_count = gif->ImageCount;
    out->width       = (unsigned int)canvas_w;
    out->height      = (unsigned int)canvas_h;
    out->frames      = calloc((size_t)out->frame_count, sizeof(RawFrame));
    if (!out->frames) {
        DGifCloseFile(gif, &error);
        return false;
    }

    size_t canvas_bytes = (size_t)canvas_w * (size_t)canvas_h * sizeof(uint32_t);
    uint32_t *canvas = calloc((size_t)canvas_w * (size_t)canvas_h, sizeof(uint32_t));
    uint32_t *before = calloc((size_t)canvas_w * (size_t)canvas_h, sizeof(uint32_t));
    if (!canvas || !before) {
        free(canvas); free(before);
        free_raw_media(out);
        DGifCloseFile(gif, &error);
        return false;
    }

    for (int fi = 0; fi < gif->ImageCount; ++fi) {
        SavedImage *img = &gif->SavedImages[fi];
        GraphicsControlBlock gcb;
        int transparent_index = NO_TRANSPARENT_COLOR;
        int disposal          = DISPOSAL_UNSPECIFIED;
        unsigned int delay_ms = 100;

        if (DGifSavedExtensionToGCB(gif, fi, &gcb) == GIF_OK) {
            transparent_index = gcb.TransparentColor;
            disposal          = gcb.DisposalMode;
            delay_ms = (gcb.DelayTime > 1)
                     ? (unsigned int)gcb.DelayTime * 10U
                     : 100U;
        }

        memcpy(before, canvas, canvas_bytes);

        ColorMapObject *cmap = img->ImageDesc.ColorMap
                             ? img->ImageDesc.ColorMap
                             : gif->SColorMap;
        blend_gif_frame(canvas, img, cmap, canvas_w, canvas_h,
                        transparent_index);

        out->frames[fi].pixels = malloc(canvas_bytes);
        if (!out->frames[fi].pixels) {
            free(canvas); free(before);
            free_raw_media(out);
            DGifCloseFile(gif, &error);
            return false;
        }
        memcpy(out->frames[fi].pixels, canvas, canvas_bytes);
        out->frames[fi].delay_ms = delay_ms;

        if (disposal == DISPOSE_BACKGROUND) {
            clear_gif_rect(canvas, canvas_w, canvas_h,
                           img->ImageDesc.Left, img->ImageDesc.Top,
                           img->ImageDesc.Width, img->ImageDesc.Height);
        } else if (disposal == DISPOSE_PREVIOUS) {
            memcpy(canvas, before, canvas_bytes);
        }
    }

    free(canvas);
    free(before);
    snprintf(out->path, sizeof(out->path), "%s", path);
    DGifCloseFile(gif, &error);
    return true;
}

static bool load_media_auto(const char *path, RawMedia *out)
{
    bool is_png = false, is_gif = false;
    if (!sniff_media_type(path, &is_png, &is_gif)) {
        fprintf(stderr, "Unsupported media type: %s (only PNG and GIF)\n",
                path);
        return false;
    }
    if (is_png) return load_png_media(path, out);
    if (is_gif) return load_gif_media(path, out);
    return false;
}

/* ------------------------------------------------------------------ */
/*  Bilinear interpolation helper                                      */
/* ------------------------------------------------------------------ */

static inline uint8_t bilerp_channel(uint32_t p00, uint32_t p10,
                                     uint32_t p01, uint32_t p11,
                                     double fx, double fy, int shift)
{
    double c00 = (double)((p00 >> shift) & 0xFF);
    double c10 = (double)((p10 >> shift) & 0xFF);
    double c01 = (double)((p01 >> shift) & 0xFF);
    double c11 = (double)((p11 >> shift) & 0xFF);
    double val = c00 * (1.0 - fx) * (1.0 - fy)
               + c10 *        fx  * (1.0 - fy)
               + c01 * (1.0 - fx) *        fy
               + c11 *        fx  *        fy;
    int iv = (int)(val + 0.5);
    if (iv < 0)   iv = 0;
    if (iv > 255) iv = 255;
    return (uint8_t)iv;
}

/* Scale source image into a box_size x box_size buffer, centered,
 * preserving aspect ratio.  Images are scaled UP or DOWN as needed
 * so the largest dimension fills the box.  Uses bilinear filtering. */
static void scale_frame_centered(const uint32_t *src, int src_w, int src_h,
                                 uint32_t *dst, int box_size)
{
    memset(dst, 0, (size_t)box_size * (size_t)box_size * sizeof(*dst));
    if (!src || src_w <= 0 || src_h <= 0) return;

    double sx = (double)box_size / (double)src_w;
    double sy = (double)box_size / (double)src_h;
    double scale = (sx < sy) ? sx : sy;

    /*
     * NOTE: the original code had  if (scale > 1.0) scale = 1.0;
     * That line prevented images smaller than box_size from being
     * upscaled, which was the reported bug.  Removed.
     */

    int out_w = (int)floor((double)src_w * scale + 0.5);
    int out_h = (int)floor((double)src_h * scale + 0.5);
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    if (out_w > box_size) out_w = box_size;
    if (out_h > box_size) out_h = box_size;

    int off_x = (box_size - out_w) / 2;
    int off_y = (box_size - out_h) / 2;

    for (int y = 0; y < out_h; ++y) {
        double src_yf = (double)y / scale;
        int sy0 = (int)src_yf;
        int sy1 = sy0 + 1;
        double fy = src_yf - (double)sy0;
        if (sy0 < 0)      sy0 = 0;
        if (sy1 < 0)      sy1 = 0;
        if (sy0 >= src_h)  sy0 = src_h - 1;
        if (sy1 >= src_h)  sy1 = src_h - 1;

        uint32_t *dst_row = dst
            + (size_t)(off_y + y) * (size_t)box_size
            + (size_t)off_x;

        for (int x = 0; x < out_w; ++x) {
            double src_xf = (double)x / scale;
            int sx0 = (int)src_xf;
            int sx1 = sx0 + 1;
            double fx = src_xf - (double)sx0;
            if (sx0 < 0)      sx0 = 0;
            if (sx1 < 0)      sx1 = 0;
            if (sx0 >= src_w)  sx0 = src_w - 1;
            if (sx1 >= src_w)  sx1 = src_w - 1;

            uint32_t p00 = src[(size_t)sy0 * (size_t)src_w + (size_t)sx0];
            uint32_t p10 = src[(size_t)sy0 * (size_t)src_w + (size_t)sx1];
            uint32_t p01 = src[(size_t)sy1 * (size_t)src_w + (size_t)sx0];
            uint32_t p11 = src[(size_t)sy1 * (size_t)src_w + (size_t)sx1];

            uint8_t b = bilerp_channel(p00, p10, p01, p11, fx, fy,  0);
            uint8_t g = bilerp_channel(p00, p10, p01, p11, fx, fy,  8);
            uint8_t r = bilerp_channel(p00, p10, p01, p11, fx, fy, 16);
            uint8_t a = bilerp_channel(p00, p10, p01, p11, fx, fy, 24);

            dst_row[x] = ((uint32_t)a << 24) | ((uint32_t)r << 16)
                       | ((uint32_t)g <<  8) |  (uint32_t)b;
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Prepared-media pipeline                                            */
/* ------------------------------------------------------------------ */

static bool prepare_media(const RawMedia *raw, int box_size, PreparedMedia *out)
{
    memset(out, 0, sizeof(*out));
    out->frame_count = raw->frame_count;
    out->box_size    = box_size;
    snprintf(out->path, sizeof(out->path), "%s", raw->path);

    out->frames    = calloc((size_t)raw->frame_count, sizeof(uint32_t *));
    out->delays_ms = calloc((size_t)raw->frame_count, sizeof(unsigned int));
    if (!out->frames || !out->delays_ms) {
        free_prepared_media(out);
        return false;
    }

    for (int i = 0; i < raw->frame_count; ++i) {
        out->frames[i] = calloc(
            (size_t)box_size * (size_t)box_size, sizeof(uint32_t));
        if (!out->frames[i]) {
            free_prepared_media(out);
            return false;
        }
        scale_frame_centered(raw->frames[i].pixels,
                             (int)raw->width, (int)raw->height,
                             out->frames[i], box_size);
        out->delays_ms[i] = raw->frames[i].delay_ms
                           ? raw->frames[i].delay_ms : 100;
    }
    return true;
}

static bool append_media_to_group(MediaGroup *group, const char *path,
                                  int box_size)
{
    if (group->count >= MAX_MEDIA_PER_GROUP) {
        fprintf(stderr, "Too many media files in one group: %s\n", path);
        return false;
    }
    RawMedia raw;
    memset(&raw, 0, sizeof(raw));
    if (!load_media_auto(path, &raw)) return false;

    bool ok = prepare_media(&raw, box_size,
                            &group->items[group->count]);
    free_raw_media(&raw);
    if (!ok) {
        fprintf(stderr, "Could not prepare media: %s\n", path);
        return false;
    }
    group->count++;
    return true;
}

static int collect_media_args(int argc, char **argv, int start_index,
                              int max_count, char **out_paths)
{
    int count = 0;
    int i = start_index;
    while (i < argc && count < max_count && !is_option_token(argv[i])) {
        out_paths[count++] = argv[i];
        i++;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/*  X11 helpers                                                        */
/* ------------------------------------------------------------------ */

static Visual *find_argb_visual(Display *dpy, int screen, int *depth_out)
{
    XVisualInfo tpl;
    tpl.screen = screen;
    int n = 0;
    XVisualInfo *infos = XGetVisualInfo(dpy, VisualScreenMask, &tpl, &n);
    if (!infos) return NULL;

    Visual *best = NULL;
    for (int i = 0; i < n; ++i) {
        if (infos[i].depth == 32 && infos[i].class == TrueColor) {
            best = infos[i].visual;
            if (depth_out) *depth_out = 32;
            break;
        }
    }
    XFree(infos);
    return best;
}

static void update_input_shape(X11State *x)
{
    if (!x->shape_available || !x->dpy || !x->win) return;

    XRectangle rect = {0, 0, DRAG_HANDLE_SIZE, DRAG_HANDLE_SIZE};
    Region r = XCreateRegion();
    XUnionRectWithRegion(&rect, r, r);
    XShapeCombineRegion(x->dpy, x->win, ShapeInput, 0, 0, r, ShapeSet);
    XDestroyRegion(r);
}

static void grab_one_hotkey(Display *dpy, Window root,
                            KeySym ks, unsigned int mods)
{
    KeyCode kc = XKeysymToKeycode(dpy, ks);
    if (!kc) return;
    const unsigned int extras[] = {0, LockMask, Mod2Mask,
                                   LockMask | Mod2Mask};
    for (size_t i = 0; i < sizeof(extras) / sizeof(extras[0]); ++i)
        XGrabKey(dpy, (int)kc, mods | extras[i], root,
                 False, GrabModeAsync, GrabModeAsync);
}

static void register_global_hotkeys(X11State *x)
{
    grab_one_hotkey(x->dpy, x->root, XK_1,  ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_2,  ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_F1, ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_F2, ControlMask);
    XFlush(x->dpy);
}

static void unregister_global_hotkeys(X11State *x)
{
    const KeySym keys[] = {XK_1, XK_2, XK_F1, XK_F2};
    const unsigned int extras[] = {0, LockMask, Mod2Mask,
                                   LockMask | Mod2Mask};
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k) {
        KeyCode kc = XKeysymToKeycode(x->dpy, keys[k]);
        if (!kc) continue;
        for (size_t i = 0; i < sizeof(extras) / sizeof(extras[0]); ++i)
            XUngrabKey(x->dpy, (int)kc,
                       ControlMask | extras[i], x->root);
    }
    XFlush(x->dpy);
}

static bool x11_init(App *app)
{
    X11State *x = &app->x11;
    memset(x, 0, sizeof(*x));

    x->dpy = XOpenDisplay(NULL);
    if (!x->dpy) {
        set_status(app, "Cannot open X display");
        return false;
    }

    x->screen   = DefaultScreen(x->dpy);
    x->root     = RootWindow(x->dpy, x->screen);
    x->screen_w = DisplayWidth(x->dpy, x->screen);
    x->screen_h = DisplayHeight(x->dpy, x->screen);
    x->box_size = app->cfg.box_size;

    x->visual = find_argb_visual(x->dpy, x->screen, &x->depth);
    if (!x->visual) {
        set_status(app, "No 32-bit ARGB visual found");
        XCloseDisplay(x->dpy);
        x->dpy = NULL;
        return false;
    }

    x->colormap = XCreateColormap(x->dpy, x->root, x->visual, AllocNone);

    XSetWindowAttributes attr;
    memset(&attr, 0, sizeof(attr));
    attr.colormap         = x->colormap;
    attr.border_pixel     = 0;
    attr.background_pixel = 0;
    attr.override_redirect = True;
    attr.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                      ButtonPressMask | ButtonReleaseMask | PointerMotionMask;

    x->win_x = x->screen_w - x->box_size - WINDOW_MARGIN;
    x->win_y = WINDOW_MARGIN;
    if (x->win_x < 0) x->win_x = 0;

    x->win = XCreateWindow(
        x->dpy, x->root,
        x->win_x, x->win_y,
        (unsigned int)x->box_size, (unsigned int)x->box_size,
        0, x->depth, InputOutput, x->visual,
        CWColormap | CWBorderPixel | CWBackPixel |
        CWOverrideRedirect | CWEventMask,
        &attr);
    if (!x->win) {
        set_status(app, "Cannot create X11 window");
        XFreeColormap(x->dpy, x->colormap);
        XCloseDisplay(x->dpy);
        x->dpy = NULL;
        return false;
    }

    x->gc = XCreateGC(x->dpy, x->win, 0, NULL);
    XStoreName(x->dpy, x->win, APP_NAME);

    /* EWMH: always on top, skip taskbar/pager, dock type */
    Atom net_wm_state      = XInternAtom(x->dpy, "_NET_WM_STATE", False);
    Atom net_wm_window_type = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE", False);

    Atom states[3];
    int sc = 0;
    states[sc++] = XInternAtom(x->dpy, "_NET_WM_STATE_ABOVE",        False);
    states[sc++] = XInternAtom(x->dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    states[sc++] = XInternAtom(x->dpy, "_NET_WM_STATE_SKIP_PAGER",   False);
    XChangeProperty(x->dpy, x->win, net_wm_state, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)states, sc);

    Atom win_type = XInternAtom(x->dpy,
                                "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(x->dpy, x->win, net_wm_window_type, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)&win_type, 1);

    Atom bypass_atom = XInternAtom(x->dpy,
                                   "_NET_WM_BYPASS_COMPOSITOR", False);
    unsigned long bypass_val = 0;
    XChangeProperty(x->dpy, x->win, bypass_atom, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&bypass_val, 1);

    x->wm_delete = XInternAtom(x->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(x->dpy, x->win, &x->wm_delete, 1);

    int shape_ev = 0, shape_err = 0;
    x->shape_available = XShapeQueryExtension(x->dpy, &shape_ev, &shape_err);
    update_input_shape(x);

    XMapRaised(x->dpy, x->win);
    register_global_hotkeys(x);
    XFlush(x->dpy);

    set_status(app, "Overlay ready");
    return true;
}

static void x11_shutdown(App *app)
{
    X11State *x = &app->x11;
    if (!x->dpy) return;
    unregister_global_hotkeys(x);
    if (x->gc)       XFreeGC(x->dpy, x->gc);
    if (x->win)      XDestroyWindow(x->dpy, x->win);
    if (x->colormap) XFreeColormap(x->dpy, x->colormap);
    XCloseDisplay(x->dpy);
    memset(x, 0, sizeof(*x));
}

static void move_window_clamped(X11State *x, int new_x, int new_y)
{
    if (!x->dpy || !x->win) return;
    new_x = clamp_int(new_x, 0, x->screen_w - x->box_size);
    new_y = clamp_int(new_y, 0, x->screen_h - x->box_size);
    if (new_x < 0) new_x = 0;
    if (new_y < 0) new_y = 0;
    x->win_x = new_x;
    x->win_y = new_y;
    XMoveWindow(x->dpy, x->win, x->win_x, x->win_y);
    XRaiseWindow(x->dpy, x->win);
    XFlush(x->dpy);
}

/* ------------------------------------------------------------------ */
/*  Variant selection                                                  */
/* ------------------------------------------------------------------ */

static int random_percent(void)
{
    return rand() % 100;
}

static int choose_variant_index(int count, int alt_chance_percent)
{
    if (count <= 1) return 0;
    if (count == 2)
        return (random_percent() < alt_chance_percent) ? 1 : 0;
    /* count >= 3 */
    int r = random_percent();
    if (r < alt_chance_percent)     return 1;
    if (r < alt_chance_percent * 2) return 2;
    return 0;
}

/* ------------------------------------------------------------------ */
/*  State / animation helpers (caller must hold app->lock)             */
/* ------------------------------------------------------------------ */

static PreparedMedia *get_current_media_locked(App *app)
{
    if (app->state == AVATAR_SHOUT && app->cfg.shout.count > 0) {
        int idx = clamp_int(app->active_shout_variant, 0,
                            app->cfg.shout.count - 1);
        return &app->cfg.shout.items[idx];
    }

    if (app->active_bank < 0 ||
        app->active_bank >= app->cfg.bank_count)
        return NULL;
    Bank *b = &app->cfg.banks[app->active_bank];
    if (!b->ready) return NULL;

    if (app->state == AVATAR_IDLE) {
        return (b->idle.count > 0) ? &b->idle.items[0] : NULL;
    }

    /* TALK state */
    if (b->talk.count <= 0) {
        return (b->idle.count > 0) ? &b->idle.items[0] : NULL;
    }
    int idx = clamp_int(app->active_talk_variant, 0, b->talk.count - 1);
    return &b->talk.items[idx];
}

static void reset_animation_locked(App *app)
{
    app->anim_frame_index = 0;
    PreparedMedia *m = get_current_media_locked(app);
    unsigned int delay = 100;
    if (m && m->frame_count > 0 && m->delays_ms)
        delay = m->delays_ms[0] ? m->delays_ms[0] : 100;
    app->next_frame_deadline_ms = now_ms() + delay;
}

static void on_state_changed_locked(App *app)
{
    if (app->state == AVATAR_TALK) {
        Bank *b = &app->cfg.banks[app->active_bank];
        app->active_talk_variant =
            choose_variant_index(b->talk.count, DEFAULT_TALK_ALT_CHANCE);
    } else if (app->state == AVATAR_SHOUT) {
        app->active_shout_variant =
            choose_variant_index(app->cfg.shout.count, 50);
    }
    reset_animation_locked(app);
    app->redraw_needed = true;
}

/* ------------------------------------------------------------------ */
/*  X11 frame upload                                                   */
/* ------------------------------------------------------------------ */

/* Build a byte buffer matching the X server's expected pixel layout.
 * Input pixels are 0xAARRGGBB.  The server visual is 32-bit TrueColor
 * so each pixel is 4 bytes; we pack per ImageByteOrder.              */
static unsigned char *build_x11_upload_buffer(Display *dpy,
                                              const uint32_t *src,
                                              int w, int h)
{
    size_t n = (size_t)w * (size_t)h;
    unsigned char *buf = malloc(n * 4);
    if (!buf) return NULL;

    int lsb = (ImageByteOrder(dpy) == LSBFirst);

    for (size_t i = 0; i < n; ++i) {
        uint32_t p = src[i];
        uint8_t a = (uint8_t)((p >> 24) & 0xFF);
        uint8_t r = (uint8_t)((p >> 16) & 0xFF);
        uint8_t g = (uint8_t)((p >>  8) & 0xFF);
        uint8_t b = (uint8_t)( p        & 0xFF);

        if (lsb) {
            buf[i * 4 + 0] = b;
            buf[i * 4 + 1] = g;
            buf[i * 4 + 2] = r;
            buf[i * 4 + 3] = a;
        } else {
            buf[i * 4 + 0] = a;
            buf[i * 4 + 1] = r;
            buf[i * 4 + 2] = g;
            buf[i * 4 + 3] = b;
        }
    }
    return buf;
}

static void render_current_frame(App *app)
{
    X11State *x = &app->x11;
    if (!x->dpy || !x->win) return;

    const uint32_t *pixels = NULL;
    int box_size = x->box_size;

    pthread_mutex_lock(&app->lock);
    PreparedMedia *m = get_current_media_locked(app);
    if (m && m->frame_count > 0 &&
        app->anim_frame_index >= 0 &&
        app->anim_frame_index < m->frame_count)
        pixels = m->frames[app->anim_frame_index];
    app->redraw_needed = false;
    pthread_mutex_unlock(&app->lock);

    if (!pixels) return;

    unsigned char *upload =
        build_x11_upload_buffer(x->dpy, pixels, box_size, box_size);
    if (!upload) return;

    XImage *xi = XCreateImage(x->dpy, x->visual,
                              (unsigned int)x->depth, ZPixmap, 0,
                              (char *)upload,
                              (unsigned int)box_size,
                              (unsigned int)box_size,
                              32, box_size * 4);
    if (!xi) {
        free(upload);
        return;
    }

    XPutImage(x->dpy, x->win, x->gc, xi, 0, 0, 0, 0,
              (unsigned int)box_size, (unsigned int)box_size);
    XFlush(x->dpy);
    XDestroyImage(xi);   /* also frees upload */
}

static void request_redraw(App *app)
{
    pthread_mutex_lock(&app->lock);
    app->redraw_needed = true;
    pthread_mutex_unlock(&app->lock);
}

/* ------------------------------------------------------------------ */
/*  Bank switching                                                     */
/* ------------------------------------------------------------------ */

static void switch_bank(App *app, int bank_index)
{
    pthread_mutex_lock(&app->lock);
    if (bank_index >= 0 &&
        bank_index < app->cfg.bank_count &&
        app->cfg.banks[bank_index].ready) {
        app->active_bank   = bank_index;
        app->state         = AVATAR_IDLE;
        app->prev_state    = AVATAR_IDLE;
        app->below_counter = 0;
        snprintf(app->status, sizeof(app->status),
                 "Switched to bank %d", bank_index + 1);
        on_state_changed_locked(app);
    }
    pthread_mutex_unlock(&app->lock);
}

/* ------------------------------------------------------------------ */
/*  X11 event handlers                                                 */
/* ------------------------------------------------------------------ */

static void handle_x11_hotkey(App *app, XKeyEvent *kev)
{
    KeySym ks = XLookupKeysym(kev, 0);
    if (!(kev->state & ControlMask)) return;
    if (ks == XK_1 || ks == XK_F1)      switch_bank(app, 0);
    else if (ks == XK_2 || ks == XK_F2) switch_bank(app, 1);
}

static void start_drag(App *app, XButtonEvent *ev)
{
    X11State *x = &app->x11;
    if (ev->button != Button1)   return;
    if (!(ev->state & ControlMask)) return;
    if (ev->x < 0 || ev->y < 0 ||
        ev->x >= DRAG_HANDLE_SIZE || ev->y >= DRAG_HANDLE_SIZE)
        return;
    x->dragging           = true;
    x->drag_start_root_x  = ev->x_root;
    x->drag_start_root_y  = ev->y_root;
    x->drag_start_win_x   = x->win_x;
    x->drag_start_win_y   = x->win_y;
    set_status(app, "Dragging overlay");
}

static void continue_drag(App *app, XMotionEvent *ev)
{
    X11State *x = &app->x11;
    (void)app;
    if (!x->dragging) return;
    int dx = ev->x_root - x->drag_start_root_x;
    int dy = ev->y_root - x->drag_start_root_y;
    move_window_clamped(x, x->drag_start_win_x + dx,
                           x->drag_start_win_y + dy);
}

static void stop_drag(App *app)
{
    X11State *x = &app->x11;
    if (!x->dragging) return;
    x->dragging = false;
    set_status(app, "Overlay moved");
}

/* ------------------------------------------------------------------ */
/*  GIF animation advancement                                          */
/* ------------------------------------------------------------------ */

static void maybe_advance_animation(App *app)
{
    pthread_mutex_lock(&app->lock);
    PreparedMedia *m = get_current_media_locked(app);
    if (!m || m->frame_count <= 1) {
        pthread_mutex_unlock(&app->lock);
        return;
    }

    uint64_t now = now_ms();
    if (now < app->next_frame_deadline_ms) {
        pthread_mutex_unlock(&app->lock);
        return;
    }

    app->anim_frame_index++;
    if (app->anim_frame_index >= m->frame_count) {
        app->anim_frame_index = 0;
        /* possibly re-roll variant at loop boundary */
        if (app->state == AVATAR_TALK) {
            Bank *b = &app->cfg.banks[app->active_bank];
            if (b->talk.count > 1) {
                app->active_talk_variant =
                    choose_variant_index(b->talk.count,
                                         DEFAULT_TALK_ALT_CHANCE);
                m = get_current_media_locked(app);
            }
        } else if (app->state == AVATAR_SHOUT &&
                   app->cfg.shout.count > 1) {
            app->active_shout_variant =
                choose_variant_index(app->cfg.shout.count, 50);
            m = get_current_media_locked(app);
        }
    }

    if (m && m->frame_count > 0) {
        unsigned int delay = m->delays_ms[app->anim_frame_index];
        if (delay < 10) delay = 10;
        app->next_frame_deadline_ms = now + delay;
        app->redraw_needed = true;
    }
    pthread_mutex_unlock(&app->lock);
}

/* ------------------------------------------------------------------ */
/*  Audio capture thread                                               */
/* ------------------------------------------------------------------ */

static void *audio_thread_main(void *arg)
{
    App *app = (App *)arg;

    pa_sample_spec ss = {
        .format   = PA_SAMPLE_S16LE,
        .rate     = AUDIO_RATE,
        .channels = AUDIO_CHANNELS
    };

    pa_buffer_attr battr;
    memset(&battr, 0xFF, sizeof(battr));
    battr.fragsize = (uint32_t)(AUDIO_FRAME_SAMPLES * sizeof(int16_t));

    int error = 0;
    pa_simple *pa = pa_simple_new(NULL, APP_NAME, PA_STREAM_RECORD,
                                  app->cfg.device_name, "mic",
                                  &ss, NULL, &battr, &error);
    if (!pa) {
        char msg[256];
        snprintf(msg, sizeof(msg), "PulseAudio open failed: %s",
                 pa_strerror(error));
        set_status(app, msg);
        return NULL;
    }

    set_status(app, "Microphone capture running");

    int16_t buffer[AUDIO_FRAME_SAMPLES];
    unsigned int above_count = 0;

    while (app->running) {
        if (pa_simple_read(pa, buffer, sizeof(buffer), &error) < 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "PulseAudio read failed: %s",
                     pa_strerror(error));
            set_status(app, msg);
            break;
        }

        double sum = 0.0, peak = 0.0;
        for (size_t i = 0; i < AUDIO_FRAME_SAMPLES; ++i) {
            double v = (double)buffer[i] / 32768.0;
            double a = fabs(v);
            sum += v * v;
            if (a > peak) peak = a;
        }
        double rms = sqrt(sum / (double)AUDIO_FRAME_SAMPLES);

        pthread_mutex_lock(&app->lock);
        app->current_level = rms;
        app->peak_level    = peak;
        app->frames_seen++;

        AvatarState old_state = app->state;
        AvatarState new_state = old_state;

        bool has_shout = (app->cfg.shout.count > 0);
        if (has_shout &&
            (peak >= app->cfg.shout_threshold ||
             rms  >= app->cfg.shout_threshold)) {
            new_state = AVATAR_SHOUT;
            app->below_counter = 0;
            above_count = AUDIO_ATTACK_FRAMES;
        } else if (rms >= app->cfg.threshold ||
                   peak >= app->cfg.threshold * 1.35) {
            above_count++;
            app->below_counter = 0;
            if (above_count >= AUDIO_ATTACK_FRAMES)
                new_state = AVATAR_TALK;
        } else {
            above_count = 0;
            if (old_state != AVATAR_IDLE) {
                if (app->release_frames == 0) {
                    new_state = AVATAR_IDLE;
                    app->below_counter = 0;
                } else {
                    app->below_counter++;
                    if (app->below_counter >= app->release_frames) {
                        new_state = AVATAR_IDLE;
                        app->below_counter = 0;
                    }
                }
            } else {
                app->below_counter = 0;
            }
        }

        if (new_state != old_state) {
            app->prev_state = old_state;
            app->state      = new_state;
            on_state_changed_locked(app);
        }
        pthread_mutex_unlock(&app->lock);
    }

    pa_simple_free(pa);
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  ncurses TUI                                                        */
/* ------------------------------------------------------------------ */

static void draw_ui(App *app)
{
    erase();
    mvprintw(0, 0, "voxframe | q quit | 1/2/F1/F2 local |"
                    " Ctrl+1/Ctrl+2 global");
    mvprintw(1, 0, "Move overlay: hold Ctrl and drag the invisible"
                    " upper-left %dx%d corner",
             DRAG_HANDLE_SIZE, DRAG_HANDLE_SIZE);
    mvprintw(2, 0, "-v return speed: %d (0=instant, 10=slowest)",
             app->cfg.return_speed);
    mvprintw(3, 0, "Threshold: %.4f | Shout threshold: %.4f |"
                    " Box size: %d px",
             app->cfg.threshold, app->cfg.shout_threshold,
             app->cfg.box_size);
    mvprintw(4, 0, "Device: %s",
             app->cfg.device_name ? app->cfg.device_name : "(default)");

    pthread_mutex_lock(&app->lock);
    int          bank    = app->active_bank + 1;
    AvatarState  state   = app->state;
    double       level   = app->current_level;
    double       peak    = app->peak_level;
    unsigned long frames = app->frames_seen;
    char status[256];
    snprintf(status, sizeof(status), "%s", app->status);
    int          win_x   = app->x11.win_x;
    int          win_y   = app->x11.win_y;
    unsigned int rel_f   = app->release_frames;
    int          af_idx  = app->anim_frame_index;
    PreparedMedia *m     = get_current_media_locked(app);
    char mpath[MAX_PATH_LEN] = "(none)";
    int  mframes = 0;
    if (m) {
        snprintf(mpath, sizeof(mpath), "%s", m->path);
        mframes = m->frame_count;
    }
    pthread_mutex_unlock(&app->lock);

    const char *sname = (state == AVATAR_IDLE)  ? "IDLE"  :
                        (state == AVATAR_TALK)  ? "TALK"  : "SHOUT";

    mvprintw(6, 0,  "Active bank: %d | State: %s | Release frames: %u",
             bank, sname, rel_f);
    mvprintw(7, 0,  "RMS: %.5f | Peak: %.5f | Audio frames: %lu",
             level, peak, frames);
    mvprintw(8, 0,  "Window position: x=%d y=%d", win_x, win_y);
    mvprintw(9, 0,  "Current media: %s", mpath);
    mvprintw(10, 0, "Animation frame: %d / %d",
             af_idx + 1, mframes > 0 ? mframes : 1);

    int bar_w = COLS > 20 ? COLS - 20 : 10;
    if (bar_w > 60) bar_w = 60;
    int fill = (int)(level * 120.0);
    fill = clamp_int(fill, 0, bar_w);

    mvprintw(12, 0, "Mic:");
    mvaddch(12, 5, '[');
    for (int i = 0; i < bar_w; ++i)
        addch(i < fill ? '#' : ' ');
    addch(']');

    mvprintw(14, 0, "Bank1 idle : %s",
             app->cfg.banks[0].idle.count > 0
                 ? app->cfg.banks[0].idle.items[0].path : "(none)");
    mvprintw(15, 0, "Bank1 talk : %d media",
             app->cfg.banks[0].talk.count);
    mvprintw(16, 0, "Bank2 idle : %s",
             app->cfg.banks[1].idle.count > 0
                 ? app->cfg.banks[1].idle.items[0].path : "(none)");
    mvprintw(17, 0, "Bank2 talk : %d media",
             app->cfg.banks[1].talk.count);
    mvprintw(18, 0, "Shout media: %d", app->cfg.shout.count);
    mvprintw(20, 0, "Status: %s", status);
    refresh();
}

/* ------------------------------------------------------------------ */
/*  Cleanup                                                            */
/* ------------------------------------------------------------------ */

static void cleanup(App *app)
{
    app->running = 0;

    if (app->audio_thread_started) {
        pthread_join(app->audio_thread, NULL);
        app->audio_thread_started = false;
    }

    x11_shutdown(app);

    for (int i = 0; i < MAX_BANKS; ++i)
        free_bank(&app->cfg.banks[i]);
    free_media_group(&app->cfg.shout);

    free(app->cfg.device_name);
    app->cfg.device_name = NULL;

    for (int i = 0; i < app->parsed.bank1_count; ++i)
        free(app->parsed.bank1_paths[i]);
    for (int i = 0; i < app->parsed.shout_count; ++i)
        free(app->parsed.shout_paths[i]);
    for (int i = 0; i < app->parsed.bank2_count; ++i)
        free(app->parsed.bank2_paths[i]);

    if (app->mutex_inited) {
        pthread_mutex_destroy(&app->lock);
        app->mutex_inited = false;
    }
}

/* ------------------------------------------------------------------ */
/*  Usage / help                                                       */
/* ------------------------------------------------------------------ */

static void print_usage(FILE *f)
{
    fprintf(f,
        "Usage:\n"
        "  %s -i idle [talk [talk_alt]] [-I shout1 [shout2]]"
        " [-b bank2_idle [bank2_talk]]\n"
        "     [-s 500] [-m] [-d pulse_source]"
        " [-t threshold] [-v 0..10]\n\n"
        "Options:\n"
        "  -i files...   1..3 PNG/GIF media for bank 1:\n"
        "                1st idle, 2nd talk,"
        " 3rd optional random talk variant\n"
        "  -I files...   1..2 PNG/GIF media for shout state\n"
        "  -b files...   1..2 PNG/GIF media for bank 2:\n"
        "                1st idle, 2nd optional talk\n"
        "  -s N|Npx      box size in pixels (default 500)\n"
        "  -d NAME       PulseAudio source name\n"
        "  -t VALUE      voice threshold 0..1 (default 0.018)\n"
        "  -v N          return speed to idle 0..10"
        " (0 instant, 10 slowest)\n"
        "  -m            list microphones, choose one,"
        " then continue\n"
        "  -h            help\n\n"
        "Notes:\n"
        "  - PNG and animated GIF are supported.\n"
        "  - The overlay remains mostly click-through.\n"
        "  - Hold Ctrl and drag the invisible upper-left"
        " corner to move it.\n",
        APP_NAME);
}

/* ------------------------------------------------------------------ */
/*  Interactive mic picker                                             */
/* ------------------------------------------------------------------ */

static int list_microphones_interactive(MicDevice *devices,
                                        int max_devices)
{
    FILE *fp = popen("pactl list short sources 2>/dev/null", "r");
    if (!fp) {
        fprintf(stderr, "Could not run pactl."
                        " Install pactl and try again.\n");
        return -1;
    }

    char line[2048];
    int count = 0;
    while (fgets(line, sizeof(line), fp) && count < max_devices) {
        char *saveptr = NULL;
        char *id      = strtok_r(line, "\t", &saveptr);
        char *name    = strtok_r(NULL, "\t", &saveptr);
        char *driver  = strtok_r(NULL, "\t", &saveptr);
        char *format  = strtok_r(NULL, "\t", &saveptr);
        char *state   = strtok_r(NULL, "\t\r\n", &saveptr);
        (void)id; (void)driver; (void)format;
        if (!name || !*name) continue;

        snprintf(devices[count].name, sizeof(devices[count].name),
                 "%s", name);
        snprintf(devices[count].extra, sizeof(devices[count].extra),
                 "%s", state ? state : "");
        count++;
    }
    pclose(fp);

    if (count <= 0) {
        fprintf(stderr, "No microphones/sources found with pactl.\n");
        return -1;
    }

    printf("Available microphones:\n\n");
    for (int i = 0; i < count; ++i) {
        printf("  %d) %s", i + 1, devices[i].name);
        if (devices[i].extra[0])
            printf("  [%s]", devices[i].extra);
        printf("\n");
    }

    printf("\nChoose a microphone number (0 = default): ");
    fflush(stdout);

    char input[64];
    if (!fgets(input, sizeof(input), stdin)) return -1;
    int choice = atoi(input);
    if (choice == 0) return 0;
    if (choice < 1 || choice > count) {
        fprintf(stderr, "Invalid choice. Using default microphone.\n");
        return 0;
    }
    return choice;
}

/* ------------------------------------------------------------------ */
/*  Argument parsing                                                   */
/* ------------------------------------------------------------------ */

static bool dup_path(char **dst, const char *src)
{
    *dst = strdup(src);
    return *dst != NULL;
}

static bool parse_args(int argc, char **argv, App *app)
{
    Config *cfg     = &app->cfg;
    ParsedPaths *pp = &app->parsed;

    memset(cfg, 0, sizeof(*cfg));
    memset(pp,  0, sizeof(*pp));

    cfg->box_size     = DEFAULT_BOX_SIZE;
    cfg->threshold    = DEFAULT_THRESHOLD;
    cfg->return_speed = DEFAULT_RETURN_SPEED;

    for (int i = 1; i < argc;) {
        if (strcmp(argv[i], "-m") == 0) {
            cfg->interactive_mic_select = true;
            i++;
        } else if (strcmp(argv[i], "-i") == 0) {
            char *paths[3] = {0};
            int count = collect_media_args(argc, argv, i + 1, 3, paths);
            if (count < 1) {
                fprintf(stderr, "-i requires 1 to 3 PNG/GIF files\n");
                return false;
            }
            pp->bank1_count = count;
            for (int k = 0; k < count; ++k)
                if (!dup_path(&pp->bank1_paths[k], paths[k]))
                    return false;
            i += 1 + count;
        } else if (strcmp(argv[i], "-I") == 0) {
            char *paths[2] = {0};
            int count = collect_media_args(argc, argv, i + 1, 2, paths);
            if (count < 1) {
                fprintf(stderr, "-I requires 1 or 2 PNG/GIF files\n");
                return false;
            }
            pp->shout_count = count;
            for (int k = 0; k < count; ++k)
                if (!dup_path(&pp->shout_paths[k], paths[k]))
                    return false;
            i += 1 + count;
        } else if (strcmp(argv[i], "-b") == 0) {
            char *paths[2] = {0};
            int count = collect_media_args(argc, argv, i + 1, 2, paths);
            if (count < 1) {
                fprintf(stderr, "-b requires 1 or 2 PNG/GIF files\n");
                return false;
            }
            pp->bank2_count = count;
            for (int k = 0; k < count; ++k)
                if (!dup_path(&pp->bank2_paths[k], paths[k]))
                    return false;
            i += 1 + count;
        } else if (strcmp(argv[i], "-s") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "-s requires a size\n");
                return false;
            }
            int sz = parse_size(argv[i + 1]);
            if (sz <= 0) {
                fprintf(stderr, "Invalid size: %s\n", argv[i + 1]);
                return false;
            }
            cfg->box_size = sz;
            i += 2;
        } else if (strcmp(argv[i], "-d") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "-d requires a device/source name\n");
                return false;
            }
            free(cfg->device_name);
            cfg->device_name = strdup(argv[i + 1]);
            if (!cfg->device_name) return false;
            i += 2;
        } else if (strcmp(argv[i], "-t") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "-t requires a numeric threshold\n");
                return false;
            }
            cfg->threshold = atof(argv[i + 1]);
            if (cfg->threshold <= 0.0 || cfg->threshold > 1.0) {
                fprintf(stderr, "Threshold must be between 0 and 1\n");
                return false;
            }
            i += 2;
        } else if (strcmp(argv[i], "-v") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "-v requires a number from 0 to 10\n");
                return false;
            }
            cfg->return_speed = atoi(argv[i + 1]);
            if (cfg->return_speed < 0 || cfg->return_speed > 10) {
                fprintf(stderr, "-v must be between 0 and 10\n");
                return false;
            }
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 ||
                   strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            exit(0);
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return false;
        }
    }

    if (pp->bank1_count < 1) {
        fprintf(stderr,
                "You must provide at least bank 1 idle media with -i\n");
        return false;
    }

    cfg->shout_threshold = cfg->threshold * 2.4;
    if (cfg->shout_threshold > 0.90)
        cfg->shout_threshold = 0.90;
    if (cfg->shout_threshold < cfg->threshold + 0.03)
        cfg->shout_threshold = cfg->threshold + 0.03;

    return true;
}

/* ------------------------------------------------------------------ */
/*  Post-parse media loading                                           */
/* ------------------------------------------------------------------ */

static bool load_all_media_after_parse(App *app)
{
    Config *cfg      = &app->cfg;
    ParsedPaths *pp  = &app->parsed;
    int box_size     = cfg->box_size;

    /* bank 1 */
    if (!append_media_to_group(&cfg->banks[0].idle,
                               pp->bank1_paths[0], box_size))
        return false;
    for (int i = 1; i < pp->bank1_count; ++i)
        if (!append_media_to_group(&cfg->banks[0].talk,
                                   pp->bank1_paths[i], box_size))
            return false;
    /* if only idle was given, use idle as talk fallback */
    if (cfg->banks[0].talk.count < 1)
        if (!append_media_to_group(&cfg->banks[0].talk,
                                   pp->bank1_paths[0], box_size))
            return false;
    cfg->banks[0].ready = true;
    cfg->bank_count = 1;

    /* shout */
    for (int i = 0; i < pp->shout_count; ++i)
        if (!append_media_to_group(&cfg->shout,
                                   pp->shout_paths[i], box_size))
            return false;

    /* bank 2 */
    if (pp->bank2_count > 0) {
        if (!append_media_to_group(&cfg->banks[1].idle,
                                   pp->bank2_paths[0], box_size))
            return false;
        for (int i = 1; i < pp->bank2_count; ++i)
            if (!append_media_to_group(&cfg->banks[1].talk,
                                       pp->bank2_paths[i], box_size))
                return false;
        if (cfg->banks[1].talk.count < 1)
            if (!append_media_to_group(&cfg->banks[1].talk,
                                       pp->bank2_paths[0], box_size))
                return false;
        cfg->banks[1].ready = true;
        cfg->bank_count = 2;
    }

    return true;
}

/* ------------------------------------------------------------------ */
/*  Local key handler (ncurses)                                        */
/* ------------------------------------------------------------------ */

static void handle_local_key(App *app, int ch)
{
    if (ch == '1' || ch == KEY_F(1))      switch_bank(app, 0);
    else if (ch == '2' || ch == KEY_F(2)) switch_bank(app, 1);
}

/* ------------------------------------------------------------------ */
/*  Signal handler                                                     */
/* ------------------------------------------------------------------ */

static void sigint_handler(int sig)
{
    (void)sig;
    g_app.running = 0;
}

/* ------------------------------------------------------------------ */
/*  main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    memset(&g_app, 0, sizeof(g_app));
    srand((unsigned int)time(NULL));

    if (!parse_args(argc, argv, &g_app)) {
        print_usage(stderr);
        return 1;
    }

    if (!load_all_media_after_parse(&g_app)) {
        fprintf(stderr, "Failed to load media.\n");
        cleanup(&g_app);
        return 1;
    }

    if (g_app.cfg.interactive_mic_select && !g_app.cfg.device_name) {
        MicDevice devices[MAX_MIC_DEVICES];
        int choice = list_microphones_interactive(devices,
                                                  MAX_MIC_DEVICES);
        if (choice > 0) {
            g_app.cfg.device_name = strdup(devices[choice - 1].name);
            if (!g_app.cfg.device_name) {
                fprintf(stderr, "Out of memory\n");
                cleanup(&g_app);
                return 1;
            }
        }
    }

    if (pthread_mutex_init(&g_app.lock, NULL) != 0) {
        fprintf(stderr, "pthread_mutex_init failed\n");
        cleanup(&g_app);
        return 1;
    }
    g_app.mutex_inited = true;

    g_app.release_frames       = compute_release_frames_from_speed(
                                     g_app.cfg.return_speed);
    g_app.running              = 1;
    g_app.active_bank          = 0;
    g_app.state                = AVATAR_IDLE;
    g_app.prev_state           = AVATAR_IDLE;
    g_app.active_talk_variant  = 0;
    g_app.active_shout_variant = 0;
    g_app.redraw_needed        = true;
    snprintf(g_app.status, sizeof(g_app.status), "Starting");

    signal(SIGINT,  sigint_handler);
    signal(SIGTERM, sigint_handler);

    if (!x11_init(&g_app)) {
        cleanup(&g_app);
        return 1;
    }

    pthread_mutex_lock(&g_app.lock);
    reset_animation_locked(&g_app);
    pthread_mutex_unlock(&g_app.lock);

    if (pthread_create(&g_app.audio_thread, NULL,
                       audio_thread_main, &g_app) != 0) {
        set_status(&g_app, "Cannot start audio thread");
        cleanup(&g_app);
        return 1;
    }
    g_app.audio_thread_started = true;

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    curs_set(0);

    while (g_app.running) {
        int ch = getch();
        if (ch == 'q' || ch == 'Q')
            g_app.running = 0;
        else if (ch != ERR)
            handle_local_key(&g_app, ch);

        while (g_app.x11.dpy && XPending(g_app.x11.dpy) > 0) {
            XEvent ev;
            XNextEvent(g_app.x11.dpy, &ev);

            switch (ev.type) {
            case Expose:
                request_redraw(&g_app);
                break;
            case KeyPress:
                handle_x11_hotkey(&g_app, &ev.xkey);
                break;
            case ButtonPress:
                start_drag(&g_app, &ev.xbutton);
                break;
            case MotionNotify:
                continue_drag(&g_app, &ev.xmotion);
                break;
            case ButtonRelease:
                stop_drag(&g_app);
                break;
            case ConfigureNotify:
                g_app.x11.win_x = ev.xconfigure.x;
                g_app.x11.win_y = ev.xconfigure.y;
                break;
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == g_app.x11.wm_delete)
                    g_app.running = 0;
                break;
            default:
                break;
            }
        }

        maybe_advance_animation(&g_app);

        bool redraw;
        pthread_mutex_lock(&g_app.lock);
        redraw = g_app.redraw_needed;
        pthread_mutex_unlock(&g_app.lock);
        if (redraw)
            render_current_frame(&g_app);

        draw_ui(&g_app);

        struct timespec ts = {0, LOOP_SLEEP_NS};
        nanosleep(&ts, NULL);
    }

    endwin();
    cleanup(&g_app);
    return 0;
}
