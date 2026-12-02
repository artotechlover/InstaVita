/*
 * InstaVita - простой клиент ленты фото для PS Vita.
 *
 * Приложение читает текстовую ленту с вашего собственного сервера/прокси
 * (адрес в ux0:data/InstaVita/config.txt) и показывает фото по одному.
 *
 * Формат ленты (GET <base>/feed.txt), одна запись на строку, поля через TAB:
 *     <image_url> <TAB> <author> <TAB> <caption>
 *
 * Управление:
 *     Вверх/Вниз или L/R  - предыдущий/следующий пост
 *     X                   - лайк (только локально, на экране)
 *     START               - обновить ленту
 *     O                   - выход
 *
 * ВНИМАНИЕ: код не компилировался и не тестировался на устройстве.
 */

#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <vita2d.h>
#include <curl/curl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONFIG_PATH  "ux0:data/InstaVita/config.txt"
#define CACERT_PATH  "ux0:data/InstaVita/cacert.pem"
#define MAX_POSTS    64
#define SCREEN_W     960
#define SCREEN_H     544
#define HEADER_H     44
#define FOOTER_H     70

#define COL_BG       RGBA8(18, 18, 18, 255)
#define COL_BAR      RGBA8(34, 34, 34, 255)
#define COL_TEXT     RGBA8(240, 240, 240, 255)
#define COL_DIM      RGBA8(160, 160, 160, 255)
#define COL_LIKE     RGBA8(237, 73, 86, 255)

typedef struct {
    unsigned char *data;
    size_t size;
} Buf;

typedef struct {
    char *image_url;
    char *author;
    char *caption;
    int liked;
} Post;

static Post posts[MAX_POSTS];
static int post_count = 0;
static int cur = 0;
static Buf feed_buf = {0};
static char base_url[256] = "";
static char status_msg[128] = "";

static vita2d_pgf *font;
static vita2d_texture *cur_tex = NULL;

/* ---------- сеть ---------- */

static void net_init(void) {
    static char net_mem[1024 * 1024];
    SceNetInitParam p;

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    p.memory = net_mem;
    p.size = sizeof(net_mem);
    p.flags = 0;
    sceNetInit(&p);
    sceNetCtlInit();
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

static size_t write_cb(void *ptr, size_t sz, size_t n, void *ud) {
    Buf *b = (Buf *)ud;
    size_t add = sz * n;
    unsigned char *np = realloc(b->data, b->size + add + 1);
    if (!np) return 0;
    b->data = np;
    memcpy(b->data + b->size, ptr, add);
    b->size += add;
    b->data[b->size] = 0;
    return add;
}

static int http_get(const char *url, Buf *out) {
    CURL *c = curl_easy_init();
    FILE *f;
    CURLcode rc;

    if (!c) return -1;
    out->data = NULL;
    out->size = 0;

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "InstaVita/0.1 (PS Vita)");

    /* Для https нужен сертификатный бандл: положите cacert.pem в data/InstaVita. */
    f = fopen(CACERT_PATH, "rb");
    if (f) {
        fclose(f);
        curl_easy_setopt(c, CURLOPT_CAINFO, CACERT_PATH);
    } else {
        /* Без бандла https не проверить; для http это не используется. */
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    rc = curl_easy_perform(c);
    curl_easy_cleanup(c);

    if (rc != CURLE_OK) {
        free(out->data);
        out->data = NULL;
        out->size = 0;
        snprintf(status_msg, sizeof(status_msg), "Network error: %s", curl_easy_strerror(rc));
        return -1;
    }
    return 0;
}

/* ---------- конфиг и лента ---------- */

static int load_config(void) {
    FILE *f = fopen(CONFIG_PATH, "r");
    size_t n;

    if (!f) return -1;
    if (!fgets(base_url, sizeof(base_url), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    n = strlen(base_url);
    while (n > 0 && (base_url[n - 1] == '\n' || base_url[n - 1] == '\r' ||
                     base_url[n - 1] == ' '  || base_url[n - 1] == '/')) {
        base_url[--n] = 0;
    }
    return n > 0 ? 0 : -1;
}

static void parse_feed(void) {
    char *line, *next;

    post_count = 0;
    if (!feed_buf.data) return;

    line = (char *)feed_buf.data;
    while (line && *line && post_count < MAX_POSTS) {
        char *tab1, *tab2;

        next = strchr(line, '\n');
        if (next) *next++ = 0;

        {
            size_t len = strlen(line);
            if (len && line[len - 1] == '\r') line[len - 1] = 0;
        }

        tab1 = strchr(line, '\t');
        if (tab1) {
            *tab1++ = 0;
            tab2 = strchr(tab1, '\t');
            if (tab2) *tab2++ = 0;

            posts[post_count].image_url = line;
            posts[post_count].author    = tab1;
            posts[post_count].caption   = tab2 ? tab2 : (char *)"";
            posts[post_count].liked     = 0;
            post_count++;
        }
        line = next;
    }
}

/* ---------- отрисовка ---------- */

static void draw_text(int x, int y, unsigned int color, float scale, const char *s) {
    vita2d_pgf_draw_text(font, x, y, color, scale, s);
}

static void draw_frame(const char *center_msg) {
    char buf[96];

    vita2d_start_drawing();
    vita2d_clear_screen();

    /* шапка */
    vita2d_draw_rectangle(0, 0, SCREEN_W, HEADER_H, COL_BAR);
    draw_text(16, 30, COL_TEXT, 1.2f, "InstaVita");
    if (post_count > 0) {
        snprintf(buf, sizeof(buf), "%d / %d", cur + 1, post_count);
        draw_text(SCREEN_W - 100, 30, COL_DIM, 1.0f, buf);
    }

    if (center_msg) {
        draw_text(SCREEN_W / 2 - 200, SCREEN_H / 2, COL_TEXT, 1.1f, center_msg);
    } else if (post_count > 0) {
        Post *p = &posts[cur];
        int area_h = SCREEN_H - HEADER_H - FOOTER_H;

        if (cur_tex) {
            float tw = (float)vita2d_texture_get_width(cur_tex);
            float th = (float)vita2d_texture_get_height(cur_tex);
            float sx = (float)SCREEN_W / tw;
            float sy = (float)area_h / th;
            float s = sx < sy ? sx : sy;
            float x = ((float)SCREEN_W - tw * s) / 2.0f;
            float y = (float)HEADER_H + ((float)area_h - th * s) / 2.0f;
            vita2d_draw_texture_scale(cur_tex, x, y, s, s);
        } else {
            draw_text(SCREEN_W / 2 - 80, HEADER_H + area_h / 2, COL_DIM, 1.0f, "Photo unavailable");
        }

        /* подвал */
        vita2d_draw_rectangle(0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H, COL_BAR);
        draw_text(16, SCREEN_H - FOOTER_H + 26, COL_TEXT, 1.1f, p->author);
        draw_text(16, SCREEN_H - FOOTER_H + 54, COL_DIM, 0.9f, p->caption);
        draw_text(SCREEN_W - 120, SCREEN_H - FOOTER_H + 40,
                  p->liked ? COL_LIKE : COL_DIM, 1.4f, p->liked ? "<3" : "</3");
    } else if (status_msg[0]) {
        draw_text(SCREEN_W / 2 - 200, SCREEN_H / 2, COL_TEXT, 1.0f, status_msg);
    }

    vita2d_end_drawing();
    vita2d_swap_buffers();
}

/* ---------- загрузка ---------- */

static void free_current_texture(void) {
    if (cur_tex) {
        vita2d_wait_rendering_done();
        vita2d_free_texture(cur_tex);
        cur_tex = NULL;
    }
}

static void load_current_image(void) {
    Buf img;

    free_current_texture();
    if (post_count == 0) return;

    draw_frame("Loading photo...");
    if (http_get(posts[cur].image_url, &img) == 0 && img.data) {
        cur_tex = vita2d_load_JPEG_buffer(img.data, img.size);
        if (!cur_tex)
            cur_tex = vita2d_load_PNG_buffer(img.data);
        free(img.data);
    }
}

static void reload_feed(void) {
    char url[320];

    free_current_texture();
    free(feed_buf.data);
    feed_buf.data = NULL;
    feed_buf.size = 0;
    post_count = 0;
    cur = 0;
    status_msg[0] = 0;

    draw_frame("Loading feed...");
    snprintf(url, sizeof(url), "%s/feed.txt", base_url);
    if (http_get(url, &feed_buf) == 0) {
        parse_feed();
        if (post_count == 0)
            snprintf(status_msg, sizeof(status_msg), "Feed is empty");
    }
    load_current_image();
}

/* ---------- main ---------- */

int main(void) {
    SceCtrlData pad;
    unsigned int prev = 0;
    int running = 1;

    vita2d_init();
    vita2d_set_clear_color(COL_BG);
    font = vita2d_load_default_pgf();

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    net_init();

    if (load_config() != 0) {
        snprintf(status_msg, sizeof(status_msg),
                 "Create ux0:data/InstaVita/config.txt (server URL)");
    } else {
        reload_feed();
    }

    while (running) {
        unsigned int pressed;

        sceCtrlPeekBufferPositive(0, &pad, 1);
        pressed = pad.buttons & ~prev;
        prev = pad.buttons;

        if (pressed & SCE_CTRL_CIRCLE) running = 0;

        if (post_count > 0) {
            if (pressed & (SCE_CTRL_DOWN | SCE_CTRL_RTRIGGER)) {
                if (cur < post_count - 1) { cur++; load_current_image(); }
            }
            if (pressed & (SCE_CTRL_UP | SCE_CTRL_LTRIGGER)) {
                if (cur > 0) { cur--; load_current_image(); }
            }
            if (pressed & SCE_CTRL_CROSS) posts[cur].liked = !posts[cur].liked;
        }

        if ((pressed & SCE_CTRL_START) && base_url[0]) reload_feed();

        draw_frame(NULL);
        sceKernelDelayThread(16000);
    }

    free_current_texture();
    free(feed_buf.data);
    vita2d_free_pgf(font);
    vita2d_fini();
    sceKernelExitProcess(0);
    return 0;
}
