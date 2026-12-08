/* Hardware-accelerated video through libmpv.
 *
 * Pipeline (no CPU copies, no software rendering):
 *   VAAPI/NVDEC decode -> mpv OpenGL renderer (scaling, color, subs on the GPU)
 *   -> GL texture whose memory is a Vulkan image (VK_KHR_external_memory_fd /
 *      GL_EXT_memory_object_fd) -> sampled directly by the Vulkan renderer.
 * Ownership is handed back and forth with exported semaphores (GL_EXT_semaphore_fd).
 * Each video runs mpv's renderer on its own thread with a headless EGL context
 * created on the same GPU as the Vulkan device (matched by DRM render node + UUID).
 *
 * Control protocol (OSC 7700, emitted by `asterm play`):
 *   ESC ] 7700 ; play ; cols=N:rows=N:loop=1:mute=1:z=N ; <path-or-url> ST
 *   ESC ] 7700 ; ctl ; pause|stop|mute|seek=+5|vol=+5|speed=1.1 ST
 * Replies written to the pty: ESC]7700;started ST, ESC]7700;ended ST, ESC]7700;error;msg ST
 */
#include "asterm.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#include <ctype.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>

#define NSLOT 3
enum { SLOT_FREE, SLOT_WRITING, SLOT_READY, SLOT_SHOWN, SLOT_RELEASING };

typedef struct {
    Tex *tex;
    int memfd, semgl_fd, semvk_fd;
    uint64_t memsize;
    GLuint mem, gltex, fbo, sem_gl, sem_vk;
    bool used;
    int state;
} Slot;

struct Video {
    uint32_t vid;
    mpv_handle *mpv;
    Term *term;
    Image *img;
    int w, h;
    Slot slot[NSLOT];
    int ready, shown;
    char *path;
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool update, pending, quit, ended, started, hw_reported;
    char error[128];
    Video *next;
};

static Video *videos;
static int wakefd = -1;
static uint32_t next_vid = 1;

void video_init(int fd) { wakefd = fd; }
static void wake(void) { uint64_t one = 1; if (wakefd >= 0 && write(wakefd, &one, sizeof one) < 0) {} }

/* ---------------------------------------------------------------- GL loader */
typedef void (*PFNGLGETINTEGERVPROC)(GLenum, GLint *);
typedef void (*PFNGLGENTEXTURESPROC)(GLsizei, GLuint *);
typedef void (*PFNGLDELETETEXTURESPROC)(GLsizei, const GLuint *);
typedef void (*PFNGLBINDTEXTUREPROC)(GLenum, GLuint);
typedef void (*PFNGLTEXPARAMETERIPROC)(GLenum, GLenum, GLint);
typedef void (*PFNGLFLUSHPROC)(void);
static struct {
    PFNGLGETSTRINGIPROC GetStringi;
    PFNGLGETINTEGERVPROC GetIntegerv;
    PFNGLGENTEXTURESPROC GenTextures;
    PFNGLDELETETEXTURESPROC DeleteTextures;
    PFNGLBINDTEXTUREPROC BindTexture;
    PFNGLTEXPARAMETERIPROC TexParameteri;
    PFNGLGENFRAMEBUFFERSPROC GenFramebuffers;
    PFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers;
    PFNGLBINDFRAMEBUFFERPROC BindFramebuffer;
    PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus;
    PFNGLFLUSHPROC Flush;
    PFNGLCREATEMEMORYOBJECTSEXTPROC CreateMemoryObjectsEXT;
    PFNGLDELETEMEMORYOBJECTSEXTPROC DeleteMemoryObjectsEXT;
    PFNGLMEMORYOBJECTPARAMETERIVEXTPROC MemoryObjectParameterivEXT;
    PFNGLIMPORTMEMORYFDEXTPROC ImportMemoryFdEXT;
    PFNGLTEXSTORAGEMEM2DEXTPROC TexStorageMem2DEXT;
    PFNGLGENSEMAPHORESEXTPROC GenSemaphoresEXT;
    PFNGLDELETESEMAPHORESEXTPROC DeleteSemaphoresEXT;
    PFNGLIMPORTSEMAPHOREFDEXTPROC ImportSemaphoreFdEXT;
    PFNGLWAITSEMAPHOREEXTPROC WaitSemaphoreEXT;
    PFNGLSIGNALSEMAPHOREEXTPROC SignalSemaphoreEXT;
    PFNGLGETUNSIGNEDBYTEI_VEXTPROC GetUnsignedBytei_vEXT;
} gl;

static bool gl_load(void) {
#define L(n) do { __extension__ gl.n = (typeof(gl.n))eglGetProcAddress("gl" #n); if (!gl.n) return false; } while (0)
    L(GetStringi); L(GetIntegerv); L(GenTextures); L(DeleteTextures); L(BindTexture); L(TexParameteri);
    L(GenFramebuffers); L(DeleteFramebuffers); L(BindFramebuffer); L(FramebufferTexture2D);
    L(CheckFramebufferStatus); L(Flush); L(CreateMemoryObjectsEXT); L(DeleteMemoryObjectsEXT);
    L(MemoryObjectParameterivEXT); L(ImportMemoryFdEXT); L(TexStorageMem2DEXT); L(GenSemaphoresEXT);
    L(DeleteSemaphoresEXT); L(ImportSemaphoreFdEXT); L(WaitSemaphoreEXT); L(SignalSemaphoreEXT);
    L(GetUnsignedBytei_vEXT);
#undef L
    return true;
}

static bool gl_has(const char *ext) {
    GLint n = 0;
    gl.GetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++)
        if (!strcmp((const char *)gl.GetStringi(GL_EXTENSIONS, i), ext)) return true;
    return false;
}

static void *get_proc(void *ctx, const char *name) { (void)ctx; return (void *)eglGetProcAddress(name); }

/* EGL display on the same GPU as the Vulkan device */
static EGLDisplay egl_display(const char *node) {
    PFNEGLQUERYDEVICESEXTPROC qd = (void *)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC qs = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    if (qd && qs && *node) {
        EGLDeviceEXT devs[16];
        EGLint n = 0;
        qd(16, devs, &n);
        for (EGLint i = 0; i < n; i++) {
            const char *rn = qs(devs[i], EGL_DRM_RENDER_NODE_FILE_EXT);
            if (rn && !strcmp(rn, node)) return eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devs[i], NULL);
        }
    }
    return eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
}

/* ---------------------------------------------------------------- render thread */
static void on_update(void *ud) {
    Video *v = ud;
    pthread_mutex_lock(&v->mu);
    v->update = true;
    pthread_cond_signal(&v->cv);
    pthread_mutex_unlock(&v->mu);
}
static void on_wakeup(void *ud) { (void)ud; wake(); }

static void fail(Video *v, const char *msg) {
    pthread_mutex_lock(&v->mu);
    snprintf(v->error, sizeof v->error, "%s", msg);
    pthread_mutex_unlock(&v->mu);
    wake();
}

static void *render_thread(void *ud) {
    Video *v = ud;
    uint8_t vk_uuid[16], gl_uuid[16] = {0};
    char node[64];
    mpv_render_context *rc = NULL;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    r_gpu_info(vk_uuid, node, sizeof node);

    dpy = egl_display(node);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) { fail(v, "EGL init failed"); goto out; }
    eglBindAPI(EGL_OPENGL_API);
    static const EGLint cattr[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
                                   EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, cattr);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { fail(v, "EGL context failed"); goto out; }
    if (!gl_load() || !gl_has("GL_EXT_memory_object_fd") || !gl_has("GL_EXT_semaphore_fd")) {
        fail(v, "GPU driver lacks GL_EXT_memory_object_fd/GL_EXT_semaphore_fd");
        goto out;
    }
    gl.GetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, gl_uuid);
    if (memcmp(gl_uuid, vk_uuid, 16)) { fail(v, "OpenGL and Vulkan picked different GPUs"); goto out; }

    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &v->slot[i];
        GLint ded = GL_TRUE;
        gl.CreateMemoryObjectsEXT(1, &s->mem);
        gl.MemoryObjectParameterivEXT(s->mem, GL_DEDICATED_MEMORY_OBJECT_EXT, &ded);
        gl.ImportMemoryFdEXT(s->mem, s->memsize, GL_HANDLE_TYPE_OPAQUE_FD_EXT, s->memfd); /* GL owns the fd now */
        s->memfd = -1;
        gl.GenTextures(1, &s->gltex);
        gl.BindTexture(GL_TEXTURE_2D, s->gltex);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
        gl.TexStorageMem2DEXT(GL_TEXTURE_2D, 1, GL_RGBA8, v->w, v->h, s->mem, 0);
        gl.GenFramebuffers(1, &s->fbo);
        gl.BindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->gltex, 0);
        if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fail(v, "shared framebuffer incomplete"); goto out; }
        gl.GenSemaphoresEXT(1, &s->sem_gl);
        gl.GenSemaphoresEXT(1, &s->sem_vk);
        gl.ImportSemaphoreFdEXT(s->sem_gl, GL_HANDLE_TYPE_OPAQUE_FD_EXT, s->semgl_fd);
        gl.ImportSemaphoreFdEXT(s->sem_vk, GL_HANDLE_TYPE_OPAQUE_FD_EXT, s->semvk_fd);
        s->semgl_fd = s->semvk_fd = -1;
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);

    mpv_opengl_init_params gip = {get_proc, NULL};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, MPV_RENDER_API_TYPE_OPENGL},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gip},
        {MPV_RENDER_PARAM_WL_DISPLAY, wl_dpy()}, /* enables zero-copy VAAPI->GL interop */
        {0},
    };
    if (mpv_render_context_create(&rc, v->mpv, params) < 0) { fail(v, "mpv OpenGL render context failed"); goto out; }
    mpv_render_context_set_update_callback(rc, on_update, v);
    const char *cmd[] = {"loadfile", v->path, NULL};
    mpv_command_async(v->mpv, 0, cmd);

    pthread_mutex_lock(&v->mu);
    while (!v->quit) {
        while (!v->update && !v->quit) pthread_cond_wait(&v->cv, &v->mu);
        if (v->quit) break;
        v->update = false;
        pthread_mutex_unlock(&v->mu);
        uint64_t flags = mpv_render_context_update(rc);
        pthread_mutex_lock(&v->mu);
        if (!(flags & MPV_RENDER_UPDATE_FRAME) && !v->pending) continue;
        /* one frame in flight to the compositor at a time keeps semaphores paired 1:1 */
        int idx = -1;
        if (v->ready < 0)
            for (int i = 0; i < NSLOT; i++)
                if (v->slot[i].state == SLOT_FREE) { idx = i; break; }
        if (idx < 0) { v->pending = true; continue; }
        v->pending = false;
        Slot *s = &v->slot[idx];
        s->state = SLOT_WRITING;
        pthread_mutex_unlock(&v->mu);

        GLenum layout = GL_LAYOUT_SHADER_READ_ONLY_EXT;
        if (s->used) gl.WaitSemaphoreEXT(s->sem_vk, 0, NULL, 1, &s->gltex, &layout);
        mpv_opengl_fbo fbo = {(int)s->fbo, v->w, v->h, GL_RGBA8};
        int flip = 0, block = 0;
        mpv_render_param rp[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flip},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
            {0},
        };
        mpv_render_context_render(rc, rp);
        gl.SignalSemaphoreEXT(s->sem_gl, 0, NULL, 1, &s->gltex, &layout);
        gl.Flush();
        s->used = true;

        pthread_mutex_lock(&v->mu);
        s->state = SLOT_READY;
        v->ready = idx;
        wake();
    }
    pthread_mutex_unlock(&v->mu);
out:
    if (rc) mpv_render_context_free(rc);
    if (ctx != EGL_NO_CONTEXT) {
        for (int i = 0; i < NSLOT; i++) {
            Slot *s = &v->slot[i];
            if (s->fbo) gl.DeleteFramebuffers(1, &s->fbo);
            if (s->gltex) gl.DeleteTextures(1, &s->gltex);
            if (s->mem) gl.DeleteMemoryObjectsEXT(1, &s->mem);
            if (s->sem_gl) gl.DeleteSemaphoresEXT(1, &s->sem_gl);
            if (s->sem_vk) gl.DeleteSemaphoresEXT(1, &s->sem_vk);
        }
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(dpy, ctx);
    }
    return NULL;
}

/* ---------------------------------------------------------------- main-thread side */
static Video *find_vid(uint32_t vid) {
    for (Video *v = videos; v; v = v->next)
        if (v->vid == vid) return v;
    return NULL;
}

static void on_released(void *ud) {
    uintptr_t k = (uintptr_t)ud;
    Video *v = find_vid((uint32_t)(k >> 2));
    if (!v) return;
    pthread_mutex_lock(&v->mu);
    v->slot[k & 3].state = SLOT_FREE;
    if (v->pending) { v->update = true; pthread_cond_signal(&v->cv); }
    pthread_mutex_unlock(&v->mu);
}

Tex *video_present(Video *v) {
    pthread_mutex_lock(&v->mu);
    int nw = v->ready, old = v->shown;
    if (nw >= 0) {
        v->slot[nw].state = SLOT_SHOWN;
        v->shown = nw;
        v->ready = -1;
        if (old >= 0) v->slot[old].state = SLOT_RELEASING;
        if (v->pending) { v->update = true; pthread_cond_signal(&v->cv); }
    }
    pthread_mutex_unlock(&v->mu);
    if (nw >= 0) {
        tex_shared_acquire(v->slot[nw].tex);
        if (old >= 0) tex_shared_release(v->slot[old].tex, on_released, (void *)(uintptr_t)((uintptr_t)v->vid << 2 | old));
        if (v->img) v->img->tex = v->slot[nw].tex;
    }
    return v->shown >= 0 ? v->slot[v->shown].tex : NULL;
}

void video_free(Video *v) {
    if (!v) return;
    for (Video **pp = &videos; *pp; pp = &(*pp)->next)
        if (*pp == v) { *pp = v->next; break; }
    pthread_mutex_lock(&v->mu);
    v->quit = true;
    pthread_cond_signal(&v->cv);
    pthread_mutex_unlock(&v->mu);
    pthread_join(v->th, NULL);
    mpv_terminate_destroy(v->mpv);
    /* the shown frame stays on screen as a still image owned by the Image */
    Tex *keep = v->shown >= 0 ? v->slot[v->shown].tex : NULL;
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &v->slot[i];
        if (s->memfd >= 0) close(s->memfd);
        if (s->semgl_fd >= 0) close(s->semgl_fd);
        if (s->semvk_fd >= 0) close(s->semvk_fd);
        if (s->tex && s->tex != keep) tex_destroy(s->tex);
    }
    if (v->img) {
        v->img->tex = keep;
        if (v->img->video == v) v->img->video = NULL;
    } else if (keep) tex_destroy(keep);
    pthread_mutex_destroy(&v->mu);
    pthread_cond_destroy(&v->cv);
    free(v->path);
    free(v);
}

void video_term_closed(Term *t) {
    for (Video *v = videos, *n; v; v = n) {
        n = v->next;
        if (v->term == t) video_free(v);
    }
}

static void reply(Term *t, const char *s) {
    char b[256];
    int n = snprintf(b, sizeof b, "\033]7700;%s\033\\", s);
    term_write(t, b, n);
}

static Video *active_video(Term *t) {
    for (Video *v = videos; v; v = v->next) /* newest first */
        if (v->term == t && !v->ended) return v;
    return NULL;
}

/* Kodi/Jellyfin .strm: a text file whose first non-comment line is the real
   location (usually a URL). mpv neither detects it nor follows it reliably. */
static char *strm_target(const char *path) {
    size_t n = strlen(path);
    if (n < 5 || strcasecmp(path + n - 5, ".strm") || strstr(path, "://")) return NULL;
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[4096], *res = NULL;
    while (!res && fgets(line, sizeof line, f)) {
        char *p = line, *e;
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
        while (isspace((unsigned char)*p)) p++;
        e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) *--e = 0;
        if (!*p || *p == '#') continue;
        if (*p == '/' || strstr(p, "://")) res = xstrdup(p);
        else { /* relative path: against the .strm's directory */
            const char *sl = strrchr(path, '/');
            int dl = sl ? (int)(sl - path) : 1;
            res = xmalloc(dl + strlen(p) + 2);
            sprintf(res, "%.*s/%s", dl, sl ? path : ".", p);
        }
    }
    fclose(f);
    return res;
}

static void play(Term *t, char *opts, const char *path) {
    int cols = 0, rows = 0, z = 0;
    bool loop = false, mute = false;
    for (char *save, *kv = strtok_r(opts, ":", &save); kv; kv = strtok_r(NULL, ":", &save)) {
        char *eq = strchr(kv, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(kv, "cols")) cols = atoi(eq);
        else if (!strcmp(kv, "rows")) rows = atoi(eq);
        else if (!strcmp(kv, "loop")) loop = atoi(eq);
        else if (!strcmp(kv, "mute")) mute = atoi(eq);
        else if (!strcmp(kv, "z")) z = atoi(eq);
    }
    uint8_t uuid[16];
    char node[64];
    if (!r_gpu_info(uuid, node, sizeof node)) { reply(t, "error;Vulkan device lacks external memory/semaphore fd support"); return; }
    if (cols <= 0) cols = t->cols - t->c.x;
    if (rows <= 0) rows = MAX(1, t->rows - 1);
    cols = CLAMP(cols, 1, t->cols);
    rows = CLAMP(rows, 1, 1000);

    char *target = strm_target(path);
    if (target) path = target;

    Video *v = xcalloc(1, sizeof *v);
    v->vid = next_vid++;
    v->term = t;
    v->ready = v->shown = -1;
    v->w = MAX(1, cols * t->cw);
    v->h = MAX(1, rows * t->ch);
    v->path = xstrdup(path);
    free(target);
    pthread_mutex_init(&v->mu, NULL);
    pthread_cond_init(&v->cv, NULL);
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &v->slot[i];
        s->memfd = s->semgl_fd = s->semvk_fd = -1;
        s->tex = tex_create_shared(v->w, v->h, &s->memfd, &s->memsize, &s->semgl_fd, &s->semvk_fd);
        if (!s->tex) {
            for (int j = 0; j < i; j++) { tex_destroy(v->slot[j].tex); close(v->slot[j].memfd); close(v->slot[j].semgl_fd); close(v->slot[j].semvk_fd); }
            free(v->path);
            free(v);
            reply(t, "error;cannot allocate shared video image");
            return;
        }
    }
    v->mpv = mpv_create();
    if (!v->mpv) {
        for (int i = 0; i < NSLOT; i++) { tex_destroy(v->slot[i].tex); close(v->slot[i].memfd); close(v->slot[i].semgl_fd); close(v->slot[i].semvk_fd); }
        free(v->path);
        free(v);
        reply(t, "error;mpv_create failed");
        return;
    }
    mpv_set_option_string(v->mpv, "vo", "libmpv");
    mpv_set_option_string(v->mpv, "hwdec", cfg.mpv_hwdec);
    if (*node) mpv_set_option_string(v->mpv, "vaapi-device", node);
    mpv_set_option_string(v->mpv, "terminal", "no");
    mpv_set_option_string(v->mpv, "input-default-bindings", "no");
    mpv_set_option_string(v->mpv, "osc", "no");
    mpv_set_option_string(v->mpv, "ytdl", "yes");
    mpv_set_option_string(v->mpv, "keep-open", "no");
    mpv_set_option_string(v->mpv, "video-sync", "audio");
    mpv_set_option_string(v->mpv, "image-display-duration", loop ? "inf" : "5");
    mpv_set_option_string(v->mpv, "loop-file", loop ? "inf" : "no");
    mpv_set_option_string(v->mpv, "mute", mute ? "yes" : "no");
    if (mpv_initialize(v->mpv) < 0) {
        mpv_terminate_destroy(v->mpv);
        for (int i = 0; i < NSLOT; i++) { tex_destroy(v->slot[i].tex); close(v->slot[i].memfd); close(v->slot[i].semgl_fd); close(v->slot[i].semvk_fd); }
        free(v->path);
        free(v);
        reply(t, "error;mpv init failed");
        return;
    }
    mpv_set_wakeup_callback(v->mpv, on_wakeup, v);

    Image *img = gfx_new_image(t, 0);
    img->w = v->w;
    img->h = v->h;
    img->video = v;
    v->img = img;
    v->next = videos;
    videos = v;
    gfx_place(t, img->id, cols, rows, z, true);
    pthread_create(&v->th, NULL, render_thread, v);
}

static void control(Term *t, const char *c) {
    Video *v = active_video(t);
    if (!v) return;
    if (!strcmp(c, "pause")) mpv_command_string(v->mpv, "cycle pause");
    else if (!strcmp(c, "mute")) mpv_command_string(v->mpv, "cycle mute");
    else if (!strcmp(c, "stop")) mpv_command_string(v->mpv, "stop");
    else if (!strncmp(c, "seek=", 5)) { const char *cmd[] = {"seek", c + 5, "relative", NULL}; mpv_command(v->mpv, cmd); }
    else if (!strncmp(c, "vol=", 4)) { const char *cmd[] = {"add", "volume", c + 4, NULL}; mpv_command(v->mpv, cmd); }
    else if (!strncmp(c, "speed=", 6)) { const char *cmd[] = {"multiply", "speed", c + 6, NULL}; mpv_command(v->mpv, cmd); }
}

void video_osc(Term *t, const char *s) {
    char *copy = xstrdup(s);
    char *cmd = copy, *rest = strchr(copy, ';');
    if (rest) *rest++ = 0;
    if (!strcmp(cmd, "play") && rest) {
        char *path = strchr(rest, ';');
        if (path) { *path++ = 0; play(t, rest, path); }
        else play(t, (char[1]){0}, rest);
    } else if (!strcmp(cmd, "ctl") && rest) control(t, rest);
    free(copy);
}

void video_poll(void) {
    uint64_t n;
    if (wakefd >= 0 && read(wakefd, &n, sizeof n) < 0) {}
    for (Video *v = videos, *next; v; v = next) {
        next = v->next;
        bool done = false;
        pthread_mutex_lock(&v->mu);
        if (*v->error) {
            char msg[160];
            snprintf(msg, sizeof msg, "error;%s", v->error);
            v->error[0] = 0;
            pthread_mutex_unlock(&v->mu);
            reply(v->term, msg);
            done = true;
        } else pthread_mutex_unlock(&v->mu);
        for (;;) {
            mpv_event *ev = mpv_wait_event(v->mpv, 0);
            if (ev->event_id == MPV_EVENT_NONE) break;
            if (ev->event_id == MPV_EVENT_FILE_LOADED && !v->started) { v->started = true; reply(v->term, "started"); }
            if (ev->event_id == MPV_EVENT_END_FILE) {
                mpv_event_end_file *ef = ev->data;
                /* REDIRECT: a playlist/.strm handed over to its entry, which loads next */
                if (ef->reason == MPV_END_FILE_REASON_REDIRECT) continue;
                if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "error;cannot play %s: %s", v->path, mpv_error_string(ef->error));
                    reply(v->term, msg);
                }
                done = true;
            }
            if (ev->event_id == MPV_EVENT_SHUTDOWN) done = true;
        }
        if (!v->hw_reported && v->shown >= 0) {
            /* report which decoder is active, e.g. "vaapi" (hardware) */
            v->hw_reported = true;
            char *hw = mpv_get_property_string(v->mpv, "hwdec-current");
            char msg[96];
            snprintf(msg, sizeof msg, "hwdec;%s", hw && *hw ? hw : "no");
            reply(v->term, msg);
            if (getenv("ASTERM_DEBUG")) fprintf(stderr, "asterm: video %u hwdec-current=%s\n", v->vid, hw ? hw : "?");
            mpv_free(hw);
        }
        if (done && !v->ended) {
            v->ended = true;
            reply(v->term, "ended");
            video_free(v);
        }
    }
    app_dirty();
}
