/*
 * voxframe.c
 *
 * Single-file Linux/X11 program for i3wm + picom:
 * - transparent floating PNG avatar overlay
 * - microphone-driven idle/talk frame switching
 * - interactive microphone picker with -m
 * - optional second bank
 * - Ctrl+drag on the upper-left corner to move the overlay
 * - local keys 1/2/F1/F2 and global X11 hotkeys Ctrl+1/Ctrl+2/Ctrl+F1/Ctrl+F2
 * - ncurses status UI
 * - -v 0..10 controls return speed to img1 (0 instant, 10 slowest)
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -pedantic -std=c11 voxframe.c -o voxframe \
 *       -lX11 -lXext -lpng -lpulse-simple -lpulse -lncurses -lm -lpthread
 */

#define _POSIX_C_SOURCE 200809L

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/shape.h>
#include <curses.h>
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
#include <time.h>
#include <unistd.h>

#define APP_NAME "voxframe"
#define MAX_BANKS 2
#define MAX_MIC_DEVICES 64
#define DEFAULT_BOX_SIZE 500
#define DEFAULT_THRESHOLD 0.018
#define DEFAULT_RETURN_SPEED 3
#define AUDIO_RATE 16000
#define AUDIO_CHANNELS 1
#define AUDIO_FRAME_SAMPLES 256
#define AUDIO_ATTACK_FRAMES 1
#define DRAG_HANDLE_SIZE 18
#define WINDOW_MARGIN 20
#define UI_SLEEP_NS 10000000L

typedef struct {
    unsigned int w;
    unsigned int h;
    uint32_t *rgba; /* 0xAARRGGBB */
    char path[1024];
} Image;

typedef struct {
    uint32_t *idle_frame;
    uint32_t *talk_frame;
    bool prepared;
} PreparedFrames;

typedef struct {
    Image idle;
    Image talk;
    PreparedFrames prepared;
    bool ready;
} Bank;

typedef struct {
    int box_size;
    char *device_name;
    double threshold;
    int return_speed;
    bool interactive_mic_select;
    Bank banks[MAX_BANKS];
    int bank_count;
} Config;

typedef struct {
    char name[512];
    char extra[512];
} MicDevice;

typedef struct {
    Display *dpy;
    int screen;
    Window root;
    Window win;
    GC gc;
    Visual *visual;
    int depth;
    Colormap colormap;
    Atom wm_delete;
    Atom net_wm_state;
    Atom net_wm_window_type;
    int screen_w;
    int screen_h;
    int box_size;
    bool shape_available;
    int win_x;
    int win_y;
    bool dragging;
    int drag_start_root_x;
    int drag_start_root_y;
    int drag_start_win_x;
    int drag_start_win_y;
} X11State;

typedef struct {
    Config cfg;
    X11State x11;

    pthread_t audio_thread;
    pthread_mutex_t lock;
    volatile sig_atomic_t running;

    int active_bank;
    bool speaking;
    bool redraw_needed;
    double current_level;
    double peak_level;
    unsigned long frames_seen;
    unsigned int below_counter;
    unsigned int release_frames;
    char status[256];
} App;

static App g_app;

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static unsigned int compute_release_frames_from_speed(int speed) {
    speed = clamp_int(speed, 0, 10);
    /* 256 samples @ 16 kHz = ~16 ms/frame. 0..10 => 0..12 frames (~0..192 ms). */
    static const unsigned int table[11] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 11, 12};
    return table[speed];
}

static void set_status(App *app, const char *msg) {
    pthread_mutex_lock(&app->lock);
    snprintf(app->status, sizeof(app->status), "%s", msg ? msg : "");
    pthread_mutex_unlock(&app->lock);
}

static int parse_size(const char *s) {
    if (!s || !*s) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end && strcmp(end, "px") == 0) {
        /* okay */
    } else if (end && *end != '\0') {
        return -1;
    }
    if (v < 32 || v > 4096) return -1;
    return (int)v;
}

static void free_image(Image *img) {
    if (!img) return;
    free(img->rgba);
    img->rgba = NULL;
    img->w = 0;
    img->h = 0;
    img->path[0] = '\0';
}

static void free_prepared(PreparedFrames *p) {
    if (!p) return;
    free(p->idle_frame);
    free(p->talk_frame);
    p->idle_frame = NULL;
    p->talk_frame = NULL;
    p->prepared = false;
}

static bool load_png_rgba(const char *path, Image *out) {
    if (!path || !out) return false;

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Cannot open PNG: %s\n", path);
        return false;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        fclose(fp);
        return false;
    }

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
    int bit_depth, color_type, interlace_method, compression_method, filter_method;
    png_get_IHDR(png, info, &w, &h, &bit_depth, &color_type,
                 &interlace_method, &compression_method, &filter_method);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB ||
        color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }

    png_read_update_info(png, info);

    png_size_t rowbytes = png_get_rowbytes(png, info);
    png_bytep *rows = calloc(h, sizeof(*rows));
    png_bytep raw = malloc(rowbytes * h);
    uint32_t *rgba = calloc((size_t)w * (size_t)h, sizeof(*rgba));
    if (!rows || !raw || !rgba) {
        free(rows);
        free(raw);
        free(rgba);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }

    for (png_uint_32 y = 0; y < h; ++y) rows[y] = raw + (size_t)y * rowbytes;

    png_read_image(png, rows);
    png_read_end(png, NULL);

    for (png_uint_32 y = 0; y < h; ++y) {
        png_bytep row = rows[y];
        for (png_uint_32 x = 0; x < w; ++x) {
            png_bytep px = &row[x * 4];
            uint8_t r = px[0], g = px[1], b = px[2], a = px[3];
            rgba[(size_t)y * w + x] = ((uint32_t)a << 24) |
                                      ((uint32_t)r << 16) |
                                      ((uint32_t)g << 8) |
                                      (uint32_t)b;
        }
    }

    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    free(rows);
    free(raw);

    free_image(out);
    out->w = (unsigned int)w;
    out->h = (unsigned int)h;
    out->rgba = rgba;
    snprintf(out->path, sizeof(out->path), "%s", path);
    return true;
}

static Visual *find_argb_visual(Display *dpy, int screen, int *depth_out) {
    XVisualInfo tpl;
    XVisualInfo *infos = NULL;
    int n = 0;

    tpl.screen = screen;
    infos = XGetVisualInfo(dpy, VisualScreenMask, &tpl, &n);
    if (!infos) return NULL;

    Visual *best = NULL;
    int best_depth = 0;
    for (int i = 0; i < n; ++i) {
        if (infos[i].depth == 32 && infos[i].class == TrueColor) {
            best = infos[i].visual;
            best_depth = infos[i].depth;
            break;
        }
    }

    if (best && depth_out) *depth_out = best_depth;
    XFree(infos);
    return best;
}

static void blit_scaled_centered(const Image *img, uint32_t *dst, int box_size) {
    size_t total = (size_t)box_size * (size_t)box_size;
    memset(dst, 0, total * sizeof(*dst));

    if (!img || !img->rgba || img->w == 0 || img->h == 0) return;

    double sx = (double)box_size / (double)img->w;
    double sy = (double)box_size / (double)img->h;
    double scale = sx < sy ? sx : sy;
    if (scale > 1.0) scale = 1.0;

    int out_w = (int)floor((double)img->w * scale + 0.5);
    int out_h = (int)floor((double)img->h * scale + 0.5);
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;

    int off_x = (box_size - out_w) / 2;
    int off_y = (box_size - out_h) / 2;

    for (int y = 0; y < out_h; ++y) {
        int src_y = (int)((double)y / scale);
        if (src_y >= (int)img->h) src_y = (int)img->h - 1;
        uint32_t *dst_row = dst + (size_t)(off_y + y) * (size_t)box_size + off_x;
        const uint32_t *src_row = img->rgba + (size_t)src_y * img->w;
        for (int x = 0; x < out_w; ++x) {
            int src_x = (int)((double)x / scale);
            if (src_x >= (int)img->w) src_x = (int)img->w - 1;
            dst_row[x] = src_row[src_x];
        }
    }
}

static bool prepare_bank_frames(Bank *bank, int box_size) {
    if (!bank || !bank->ready) return false;

    free_prepared(&bank->prepared);

    size_t pixels = (size_t)box_size * (size_t)box_size;
    bank->prepared.idle_frame = calloc(pixels, sizeof(uint32_t));
    bank->prepared.talk_frame = calloc(pixels, sizeof(uint32_t));
    if (!bank->prepared.idle_frame || !bank->prepared.talk_frame) {
        free_prepared(&bank->prepared);
        return false;
    }

    blit_scaled_centered(&bank->idle, bank->prepared.idle_frame, box_size);
    blit_scaled_centered(&bank->talk, bank->prepared.talk_frame, box_size);
    bank->prepared.prepared = true;
    return true;
}

static bool prepare_all_frames(App *app) {
    for (int i = 0; i < app->cfg.bank_count; ++i) {
        if (app->cfg.banks[i].ready && !prepare_bank_frames(&app->cfg.banks[i], app->cfg.box_size)) {
            return false;
        }
    }
    return true;
}

static void update_input_shape(X11State *x) {
    if (!x->shape_available || !x->dpy || !x->win) return;

    XRectangle rect;
    rect.x = 0;
    rect.y = 0;
    rect.width = DRAG_HANDLE_SIZE;
    rect.height = DRAG_HANDLE_SIZE;

    Region r = XCreateRegion();
    XUnionRectWithRegion(&rect, r, r);
    XShapeCombineRegion(x->dpy, x->win, ShapeInput, 0, 0, r, ShapeSet);
    XDestroyRegion(r);
}

static void grab_one_hotkey(Display *dpy, Window root, KeySym ks, unsigned int mods) {
    KeyCode kc = XKeysymToKeycode(dpy, ks);
    if (!kc) return;

    const unsigned int extra_masks[] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
    for (size_t i = 0; i < sizeof(extra_masks) / sizeof(extra_masks[0]); ++i) {
        XGrabKey(dpy, (int)kc, mods | extra_masks[i], root, False, GrabModeAsync, GrabModeAsync);
    }
}

static void register_global_hotkeys(X11State *x) {
    grab_one_hotkey(x->dpy, x->root, XK_1, ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_2, ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_F1, ControlMask);
    grab_one_hotkey(x->dpy, x->root, XK_F2, ControlMask);
    XFlush(x->dpy);
}

static void unregister_global_hotkeys(X11State *x) {
    const KeySym keys[] = {XK_1, XK_2, XK_F1, XK_F2};
    const unsigned int extra_masks[] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};

    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k) {
        KeyCode kc = XKeysymToKeycode(x->dpy, keys[k]);
        if (!kc) continue;
        for (size_t i = 0; i < sizeof(extra_masks) / sizeof(extra_masks[0]); ++i) {
            XUngrabKey(x->dpy, (int)kc, ControlMask | extra_masks[i], x->root);
        }
    }
    XFlush(x->dpy);
}

static bool x11_init(App *app) {
    X11State *x = &app->x11;
    memset(x, 0, sizeof(*x));

    x->dpy = XOpenDisplay(NULL);
    if (!x->dpy) {
        set_status(app, "Cannot open X display");
        return false;
    }

    x->screen = DefaultScreen(x->dpy);
    x->root = RootWindow(x->dpy, x->screen);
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
    attr.colormap = x->colormap;
    attr.border_pixel = 0;
    attr.background_pixel = 0;
    attr.override_redirect = True;
    attr.event_mask = ExposureMask | StructureNotifyMask | ButtonPressMask |
                      ButtonReleaseMask | PointerMotionMask;

    x->win_x = x->screen_w - x->box_size - WINDOW_MARGIN;
    x->win_y = WINDOW_MARGIN;
    if (x->win_x < 0) x->win_x = 0;

    x->win = XCreateWindow(x->dpy, x->root,
                           x->win_x, x->win_y,
                           (unsigned int)x->box_size,
                           (unsigned int)x->box_size,
                           0,
                           x->depth,
                           InputOutput,
                           x->visual,
                           CWColormap | CWBorderPixel | CWBackPixel | CWOverrideRedirect | CWEventMask,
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

    x->net_wm_state = XInternAtom(x->dpy, "_NET_WM_STATE", False);
    x->net_wm_window_type = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE", False);

    Atom states[3];
    int state_count = 0;
    states[state_count++] = XInternAtom(x->dpy, "_NET_WM_STATE_ABOVE", False);
    states[state_count++] = XInternAtom(x->dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
    states[state_count++] = XInternAtom(x->dpy, "_NET_WM_STATE_SKIP_PAGER", False);
    XChangeProperty(x->dpy, x->win, x->net_wm_state, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)states, state_count);

    Atom win_type = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(x->dpy, x->win, x->net_wm_window_type, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)&win_type, 1);

    Atom bypass_atom = XInternAtom(x->dpy, "_NET_WM_BYPASS_COMPOSITOR", False);
    unsigned long bypass = 0;
    XChangeProperty(x->dpy, x->win, bypass_atom, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&bypass, 1);

    x->wm_delete = XInternAtom(x->dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(x->dpy, x->win, &x->wm_delete, 1);

    int shape_event_base = 0;
    int shape_error_base = 0;
    x->shape_available = XShapeQueryExtension(x->dpy, &shape_event_base, &shape_error_base);
    update_input_shape(x);

    XMapRaised(x->dpy, x->win);
    register_global_hotkeys(x);
    XFlush(x->dpy);

    set_status(app, "Overlay ready");
    return true;
}

static void x11_shutdown(App *app) {
    X11State *x = &app->x11;
    if (!x->dpy) return;

    unregister_global_hotkeys(x);
    if (x->gc) XFreeGC(x->dpy, x->gc);
    if (x->win) XDestroyWindow(x->dpy, x->win);
    if (x->colormap) XFreeColormap(x->dpy, x->colormap);
    XCloseDisplay(x->dpy);
    memset(x, 0, sizeof(*x));
}

static const uint32_t *current_frame_locked(App *app) {
    if (app->active_bank < 0 || app->active_bank >= app->cfg.bank_count) return NULL;
    Bank *b = &app->cfg.banks[app->active_bank];
    if (!b->ready || !b->prepared.prepared) return NULL;
    return app->speaking ? b->prepared.talk_frame : b->prepared.idle_frame;
}

static void render_current_frame(App *app) {
    X11State *x = &app->x11;
    if (!x->dpy || !x->win) return;

    const uint32_t *pixels = NULL;
    pthread_mutex_lock(&app->lock);
    pixels = current_frame_locked(app);
    app->redraw_needed = false;
    pthread_mutex_unlock(&app->lock);
    if (!pixels) return;

    XImage *xi = XCreateImage(x->dpy, x->visual, (unsigned int)x->depth, ZPixmap,
                              0, (char *)pixels,
                              (unsigned int)x->box_size, (unsigned int)x->box_size,
                              32, 0);
    if (!xi) return;

    XPutImage(x->dpy, x->win, x->gc, xi, 0, 0, 0, 0,
              (unsigned int)x->box_size, (unsigned int)x->box_size);
    XFlush(x->dpy);

    xi->data = NULL;
    XDestroyImage(xi);
}

static void request_redraw(App *app) {
    pthread_mutex_lock(&app->lock);
    app->redraw_needed = true;
    pthread_mutex_unlock(&app->lock);
}

static void move_window_clamped(X11State *x, int new_x, int new_y) {
    if (!x->dpy || !x->win) return;
    if (new_x < 0) new_x = 0;
    if (new_y < 0) new_y = 0;
    if (new_x > x->screen_w - x->box_size) new_x = x->screen_w - x->box_size;
    if (new_y > x->screen_h - x->box_size) new_y = x->screen_h - x->box_size;
    if (new_x < 0) new_x = 0;
    if (new_y < 0) new_y = 0;
    x->win_x = new_x;
    x->win_y = new_y;
    XMoveWindow(x->dpy, x->win, x->win_x, x->win_y);
    XRaiseWindow(x->dpy, x->win);
    XFlush(x->dpy);
}

static void switch_bank(App *app, int bank_index) {
    bool changed = false;
    pthread_mutex_lock(&app->lock);
    if (bank_index >= 0 && bank_index < app->cfg.bank_count && app->cfg.banks[bank_index].ready) {
        changed = (app->active_bank != bank_index);
        app->active_bank = bank_index;
        app->redraw_needed = true;
        snprintf(app->status, sizeof(app->status), "Switched to bank %d", bank_index + 1);
    }
    pthread_mutex_unlock(&app->lock);
    if (changed) XRaiseWindow(app->x11.dpy, app->x11.win);
}

static void handle_x11_hotkey(App *app, XKeyEvent *kev) {
    KeySym ks = XLookupKeysym(kev, 0);
    if (!(kev->state & ControlMask)) return;
    if (ks == XK_1 || ks == XK_F1) {
        switch_bank(app, 0);
    } else if (ks == XK_2 || ks == XK_F2) {
        switch_bank(app, 1);
    }
}

static void start_drag(App *app, XButtonEvent *ev) {
    X11State *x = &app->x11;
    if (ev->button != Button1) return;
    if (!(ev->state & ControlMask)) return;
    if (ev->x < 0 || ev->y < 0 || ev->x >= DRAG_HANDLE_SIZE || ev->y >= DRAG_HANDLE_SIZE) return;

    x->dragging = true;
    x->drag_start_root_x = ev->x_root;
    x->drag_start_root_y = ev->y_root;
    x->drag_start_win_x = x->win_x;
    x->drag_start_win_y = x->win_y;
    set_status(app, "Dragging overlay");
}

static void continue_drag(App *app, XMotionEvent *ev) {
    X11State *x = &app->x11;
    if (!x->dragging) return;
    int dx = ev->x_root - x->drag_start_root_x;
    int dy = ev->y_root - x->drag_start_root_y;
    move_window_clamped(x, x->drag_start_win_x + dx, x->drag_start_win_y + dy);
    (void)app;
}

static void stop_drag(App *app) {
    X11State *x = &app->x11;
    if (!x->dragging) return;
    x->dragging = false;
    set_status(app, "Overlay moved");
}

static void *audio_thread_main(void *arg) {
    App *app = (App *)arg;

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = AUDIO_RATE;
    ss.channels = AUDIO_CHANNELS;

    pa_buffer_attr attr;
    memset(&attr, 0xFF, sizeof(attr));
    attr.fragsize = (uint32_t)(AUDIO_FRAME_SAMPLES * sizeof(int16_t));

    int error = 0;
    pa_simple *pa = pa_simple_new(NULL, APP_NAME, PA_STREAM_RECORD,
                                  app->cfg.device_name, "mic",
                                  &ss, NULL, &attr, &error);
    if (!pa) {
        char msg[256];
        snprintf(msg, sizeof(msg), "PulseAudio open failed: %s", pa_strerror(error));
        set_status(app, msg);
        return NULL;
    }

    set_status(app, "Microphone capture running");

    int16_t buffer[AUDIO_FRAME_SAMPLES];
    unsigned int above_count = 0;

    while (app->running) {
        if (pa_simple_read(pa, buffer, sizeof(buffer), &error) < 0) {
            char msg[256];
            snprintf(msg, sizeof(msg), "PulseAudio read failed: %s", pa_strerror(error));
            set_status(app, msg);
            break;
        }

        double sum = 0.0;
        double peak = 0.0;
        for (size_t i = 0; i < AUDIO_FRAME_SAMPLES; ++i) {
            double v = (double)buffer[i] / 32768.0;
            double a = fabs(v);
            sum += v * v;
            if (a > peak) peak = a;
        }
        double rms = sqrt(sum / (double)AUDIO_FRAME_SAMPLES);

        bool changed = false;
        pthread_mutex_lock(&app->lock);
        bool old_speaking = app->speaking;

        app->current_level = rms;
        app->peak_level = peak;
        app->frames_seen++;

        if (rms >= app->cfg.threshold) {
            above_count++;
            app->below_counter = 0;
            if (above_count >= AUDIO_ATTACK_FRAMES) {
                app->speaking = true;
            }
        } else {
            above_count = 0;
            if (app->speaking) {
                if (app->release_frames == 0) {
                    app->speaking = false;
                    app->below_counter = 0;
                } else {
                    app->below_counter++;
                    if (app->below_counter >= app->release_frames) {
                        app->speaking = false;
                        app->below_counter = 0;
                    }
                }
            } else {
                app->below_counter = 0;
            }
        }

        changed = (old_speaking != app->speaking);
        if (changed) app->redraw_needed = true;
        pthread_mutex_unlock(&app->lock);
    }

    pa_simple_free(pa);
    return NULL;
}

static void draw_ui(App *app) {
    erase();
    mvprintw(0, 0, "voxframe | q quit | 1/2/F1/F2 local | Ctrl+1/Ctrl+2 global");
    mvprintw(1, 0, "Move overlay: hold Ctrl and drag the invisible upper-left %dx%d corner", DRAG_HANDLE_SIZE, DRAG_HANDLE_SIZE);
    mvprintw(2, 0, "-v return speed: %d (0=instant, 10=slowest)", app->cfg.return_speed);
    mvprintw(3, 0, "Box size: %d px", app->cfg.box_size);
    mvprintw(4, 0, "Threshold: %.4f", app->cfg.threshold);
    mvprintw(5, 0, "Device: %s", app->cfg.device_name ? app->cfg.device_name : "(default)");

    pthread_mutex_lock(&app->lock);
    int bank = app->active_bank + 1;
    bool speaking = app->speaking;
    double level = app->current_level;
    double peak = app->peak_level;
    unsigned long frames = app->frames_seen;
    char status[256];
    snprintf(status, sizeof(status), "%s", app->status);
    int win_x = app->x11.win_x;
    int win_y = app->x11.win_y;
    unsigned int release_frames = app->release_frames;
    pthread_mutex_unlock(&app->lock);

    mvprintw(7, 0, "Active bank: %d", bank);
    mvprintw(8, 0, "State: %s", speaking ? "TALKING" : "IDLE");
    mvprintw(9, 0, "RMS level: %.5f", level);
    mvprintw(10, 0, "Peak level: %.5f", peak);
    mvprintw(11, 0, "Audio frames: %lu", frames);
    mvprintw(12, 0, "Window position: x=%d y=%d", win_x, win_y);
    mvprintw(13, 0, "Release frames: %u", release_frames);

    int bar_w = COLS > 20 ? COLS - 20 : 10;
    if (bar_w > 60) bar_w = 60;
    int fill = (int)(level * 120.0);
    if (fill > bar_w) fill = bar_w;
    if (fill < 0) fill = 0;

    mvprintw(15, 0, "Mic:");
    mvaddch(15, 5, '[');
    for (int i = 0; i < bar_w; ++i) addch(i < fill ? '#' : ' ');
    addch(']');

    mvprintw(17, 0, "Bank 1 idle: %s", app->cfg.banks[0].idle.path[0] ? app->cfg.banks[0].idle.path : "(none)");
    mvprintw(18, 0, "Bank 1 talk: %s", app->cfg.banks[0].talk.path[0] ? app->cfg.banks[0].talk.path : "(none)");
    mvprintw(19, 0, "Bank 2 idle: %s", app->cfg.banks[1].idle.path[0] ? app->cfg.banks[1].idle.path : "(none)");
    mvprintw(20, 0, "Bank 2 talk: %s", app->cfg.banks[1].talk.path[0] ? app->cfg.banks[1].talk.path : "(none)");
    mvprintw(22, 0, "Status: %s", status);
    refresh();
}

static void cleanup(App *app) {
    app->running = 0;
    if (app->audio_thread) pthread_join(app->audio_thread, NULL);

    x11_shutdown(app);

    for (int i = 0; i < MAX_BANKS; ++i) {
        free_image(&app->cfg.banks[i].idle);
        free_image(&app->cfg.banks[i].talk);
        free_prepared(&app->cfg.banks[i].prepared);
    }

    free(app->cfg.device_name);
    app->cfg.device_name = NULL;
    pthread_mutex_destroy(&app->lock);
}

static void print_usage(FILE *f) {
    fprintf(f,
            "Usage:\n"
            "  %s -i idle.png talk.png [-b idle2.png talk2.png] [-s 500] [-m] [-d pulse_source] [-t threshold] [-v 0..10]\n\n"
            "Options:\n"
            "  -i A B     bank 1 idle/talk PNGs\n"
            "  -b A B     bank 2 idle/talk PNGs\n"
            "  -s N|Npx   box size in pixels (default 500)\n"
            "  -d NAME    PulseAudio source name\n"
            "  -t VALUE   voice threshold, 0..1 (default 0.018)\n"
            "  -v N       return speed to img1, 0..10 (0 instant, 10 slowest)\n"
            "  -m         list microphones, choose one, then continue\n"
            "  -h         help\n",
            APP_NAME);
}

static int list_microphones_interactive(MicDevice *devices, int max_devices) {
    FILE *fp = popen("pactl list short sources 2>/dev/null", "r");
    if (!fp) {
        fprintf(stderr, "Could not run pactl. Install pactl and try again.\n");
        return -1;
    }

    char line[2048];
    int count = 0;
    while (fgets(line, sizeof(line), fp) && count < max_devices) {
        char *saveptr = NULL;
        char *id = strtok_r(line, "\t", &saveptr);
        char *name = strtok_r(NULL, "\t", &saveptr);
        char *driver = strtok_r(NULL, "\t", &saveptr);
        char *format = strtok_r(NULL, "\t", &saveptr);
        char *state = strtok_r(NULL, "\t\r\n", &saveptr);
        (void)id;
        (void)driver;
        (void)format;

        if (!name || !*name) continue;

        snprintf(devices[count].name, sizeof(devices[count].name), "%s", name);
        snprintf(devices[count].extra, sizeof(devices[count].extra), "%s", state ? state : "");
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
        if (devices[i].extra[0]) printf("  [%s]", devices[i].extra);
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

static bool parse_args(int argc, char **argv, Config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->box_size = DEFAULT_BOX_SIZE;
    cfg->threshold = DEFAULT_THRESHOLD;
    cfg->return_speed = DEFAULT_RETURN_SPEED;

    for (int i = 1; i < argc;) {
        if (strcmp(argv[i], "-m") == 0) {
            cfg->interactive_mic_select = true;
            i++;
        } else if (strcmp(argv[i], "-i") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "-i requires two PNG files\n");
                return false;
            }
            if (!load_png_rgba(argv[i + 1], &cfg->banks[0].idle)) return false;
            if (!load_png_rgba(argv[i + 2], &cfg->banks[0].talk)) return false;
            cfg->banks[0].ready = true;
            if (cfg->bank_count < 1) cfg->bank_count = 1;
            i += 3;
        } else if (strcmp(argv[i], "-b") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "-b requires two PNG files\n");
                return false;
            }
            if (!load_png_rgba(argv[i + 1], &cfg->banks[1].idle)) return false;
            if (!load_png_rgba(argv[i + 2], &cfg->banks[1].talk)) return false;
            cfg->banks[1].ready = true;
            if (cfg->bank_count < 2) cfg->bank_count = 2;
            i += 3;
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
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            exit(0);
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return false;
        }
    }

    if (!cfg->banks[0].ready) {
        fprintf(stderr, "You must provide at least bank 1 with -i idle.png talk.png\n");
        return false;
    }
    if (cfg->bank_count == 0 && cfg->banks[0].ready) cfg->bank_count = 1;
    return true;
}

static void handle_local_key(App *app, int ch) {
    if (ch == '1' || ch == KEY_F(1)) {
        switch_bank(app, 0);
    } else if (ch == '2' || ch == KEY_F(2)) {
        switch_bank(app, 1);
    }
}

static void sigint_handler(int sig) {
    (void)sig;
    g_app.running = 0;
}

int main(int argc, char **argv) {
    memset(&g_app, 0, sizeof(g_app));

    if (!parse_args(argc, argv, &g_app.cfg)) {
        print_usage(stderr);
        return 1;
    }

    if (g_app.cfg.interactive_mic_select && !g_app.cfg.device_name) {
        MicDevice devices[MAX_MIC_DEVICES];
        int choice = list_microphones_interactive(devices, MAX_MIC_DEVICES);
        if (choice > 0) {
            g_app.cfg.device_name = strdup(devices[choice - 1].name);
            if (!g_app.cfg.device_name) {
                fprintf(stderr, "Out of memory\n");
                return 1;
            }
        }
    }

    if (pthread_mutex_init(&g_app.lock, NULL) != 0) {
        fprintf(stderr, "pthread_mutex_init failed\n");
        return 1;
    }

    g_app.release_frames = compute_release_frames_from_speed(g_app.cfg.return_speed);
    g_app.running = 1;
    g_app.active_bank = 0;
    g_app.redraw_needed = true;
    snprintf(g_app.status, sizeof(g_app.status), "Starting");

    if (!prepare_all_frames(&g_app)) {
        fprintf(stderr, "Could not prepare scaled frames\n");
        cleanup(&g_app);
        return 1;
    }

    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);

    if (!x11_init(&g_app)) {
        cleanup(&g_app);
        return 1;
    }

    if (pthread_create(&g_app.audio_thread, NULL, audio_thread_main, &g_app) != 0) {
        set_status(&g_app, "Cannot start audio thread");
        cleanup(&g_app);
        return 1;
    }

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    curs_set(0);

    while (g_app.running) {
        int ch = getch();
        if (ch == 'q' || ch == 'Q') {
            g_app.running = 0;
        } else if (ch != ERR) {
            handle_local_key(&g_app, ch);
        }

        while (g_app.x11.dpy && XPending(g_app.x11.dpy) > 0) {
            XEvent ev;
            XNextEvent(g_app.x11.dpy, &ev);

            if (ev.type == Expose) {
                request_redraw(&g_app);
            } else if (ev.type == KeyPress) {
                handle_x11_hotkey(&g_app, &ev.xkey);
            } else if (ev.type == ButtonPress) {
                start_drag(&g_app, &ev.xbutton);
            } else if (ev.type == MotionNotify) {
                continue_drag(&g_app, &ev.xmotion);
            } else if (ev.type == ButtonRelease) {
                stop_drag(&g_app);
            } else if (ev.type == ConfigureNotify) {
                g_app.x11.win_x = ev.xconfigure.x;
                g_app.x11.win_y = ev.xconfigure.y;
            } else if (ev.type == ClientMessage) {
                if ((Atom)ev.xclient.data.l[0] == g_app.x11.wm_delete) {
                    g_app.running = 0;
                }
            }
        }

        bool redraw = false;
        pthread_mutex_lock(&g_app.lock);
        redraw = g_app.redraw_needed;
        pthread_mutex_unlock(&g_app.lock);
        if (redraw) render_current_frame(&g_app);

        draw_ui(&g_app);
        struct timespec ts = {0, UI_SLEEP_NS};
        nanosleep(&ts, NULL);
    }

    endwin();
    cleanup(&g_app);
    return 0;
}
