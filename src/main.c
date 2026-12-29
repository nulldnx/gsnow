#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

typedef struct { uint8_t r, g, b; } Color;
typedef struct { char ch; uint8_t r, g, b; bool bold; } Cell;

static const Color BG     = { 0x28, 0x28, 0x28 };
static const Color GRAY   = { 0x92, 0x83, 0x74 };
static const Color SAND   = { 0xA8, 0x99, 0x84 };
static const Color CREAM  = { 0xEB, 0xDB, 0xB2 };
static const Color GREEN  = { 0xA9, 0xB6, 0x65 };
static const Color GREEN_D= { 0x6C, 0x78, 0x2E };
static const Color AQUA   = { 0x89, 0xB4, 0x82 };
static const Color BLUE   = { 0x7D, 0xAE, 0xA3 };
static const Color YELLOW = { 0xD8, 0xA6, 0x57 };
static const Color ORANGE = { 0xE7, 0x8A, 0x4E };
static const Color PURPLE = { 0xD3, 0x86, 0x9B };
static const Color BROWN  = { 0x7C, 0x50, 0x36 };

typedef struct { float x, y, speed, phase; char ch; } Flake;
typedef struct { float x, y, vx, vy, age, life; bool active; } Smoke;

#define MAX_FLAKES 150
#define MAX_SMOKE 35

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_resized = 1;
static struct termios g_old_tty;
static bool g_tty_saved = false;

static void handle_sigint(int s) { (void)s; g_running = 0; }
static void handle_sigwinch(int s) { (void)s; g_resized = 1; }
static void restore_tty(void) {
    if (g_tty_saved) { tcsetattr(STDIN_FILENO, TCSADRAIN, &g_old_tty); g_tty_saved = false; }
    const char *seq = "\033[0m\033[?25h\033[?1049l";
    (void)!write(STDOUT_FILENO, seq, strlen(seq));
}
static double rand_d(void) { return (double)rand() / (double)RAND_MAX; }
static uint8_t lerp_u8(uint8_t a, uint8_t b, double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return (uint8_t)(a + (b - a) * t);
}
static Color blend_c(Color a, Color b, double t) {
    return (Color){ lerp_u8(a.r, b.r, t), lerp_u8(a.g, b.g, t), lerp_u8(a.b, b.b, t) };
}
static void get_term_size(int *cols, int *rows) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        *cols = ws.ws_col; *rows = ws.ws_row;
    } else { *cols = 80; *rows = 24; }
}
static double now_sec(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static void put_cell(Cell *fb, int cols, int rows, int x, int y, char ch, Color c, bool bold) {
    if (x < 0 || x >= cols || y < 0 || y >= rows || ch == ' ') return;
    fb[y * cols + x] = (Cell){ ch, c.r, c.g, c.b, bold };
}
static void put_str(Cell *fb, int cols, int rows, int x, int y, const char *s, Color c, bool bold) {
    for (int i = 0; s[i] != '\0'; i++) put_cell(fb, cols, rows, x + i, y, s[i], c, bold);
}
typedef struct { char *data; size_t len, cap; } Buf;
static void buf_append(Buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 32768;
        while (ncap < b->len + n + 1) ncap *= 2;
        char *p = realloc(b->data, ncap); if (!p) return;
        b->data = p; b->cap = ncap;
    }
    memcpy(b->data + b->len, s, n); b->len += n; b->data[b->len] = '\0';
}

static const char *CABIN[] = {
    "        /\\          ",
    "       /  \\    ||   ",
    "      /    \\   ||   ",
    "     /______\\__||   ",
    "    |  .--.  |  |   ",
    "    |  |__|  |  |   ",
    "    |  __    |  |   ",
    "____|_|  |___|__|___"
};
static const int CABIN_H = 8;

int main(void) {
    srand((unsigned int)(time(NULL) ^ getpid()));
    struct sigaction sa_i = {0}; sa_i.sa_handler = handle_sigint;
    sigaction(SIGINT, &sa_i, NULL); sigaction(SIGTERM, &sa_i, NULL);
    struct sigaction sa_w = {0}; sa_w.sa_handler = handle_sigwinch;
    sigaction(SIGWINCH, &sa_w, NULL);

    if (tcgetattr(STDIN_FILENO, &g_old_tty) == 0) {
        g_tty_saved = true;
        struct termios raw = g_old_tty;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSADRAIN, &raw);
    }
    atexit(restore_tty);

    char init_seq[128];
    int init_len = snprintf(init_seq, sizeof(init_seq), "\033[?1049h\033[?25l\033[48;2;%u;%u;%um\033[2J\033[H", BG.r, BG.g, BG.b);
    (void)!write(STDOUT_FILENO, init_seq, (size_t)init_len);

    int cols = 80, rows = 24;
    Cell *fb = NULL, *prev_fb = NULL;
    Flake flakes[MAX_FLAKES];
    Smoke smoke[MAX_SMOKE];
    memset(smoke, 0, sizeof(smoke));

    bool paused = false;
    float wind = 2.0f;
    Buf out = {0};
    double last_time = now_sec(), t_elapsed = 0.0;
    double next_smoke = last_time + 0.2;
    int ground_y = 21;

    while (g_running) {
        double now = now_sec();
        double dt = now - last_time; if (dt > 0.1) dt = 0.1;
        last_time = now;

        for (;;) {
            fd_set rfds; FD_ZERO(&rfds); FD_SET(STDIN_FILENO, &rfds);
            struct timeval tv = {0, 0};
            if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) <= 0) break;
            unsigned char ch = 0;
            if (read(STDIN_FILENO, &ch, 1) <= 0) break;
            if (ch == 'q' || ch == 'Q' || ch == 27 || ch == 3) { g_running = 0; break; }
            else if (ch == ' ' || ch == 'p' || ch == 'P') paused = !paused;
            else if (ch == 'r' || ch == 'R') g_resized = 1;
            else if (ch == 'w' || ch == 'W') wind = (wind > 0.0f) ? -3.0f : 2.5f;
        }
        if (!g_running) break;

        if (g_resized) {
            g_resized = 0;
            get_term_size(&cols, &rows);
            free(fb); free(prev_fb);
            size_t total = (size_t)cols * (size_t)rows;
            fb = calloc(total, sizeof(Cell));
            prev_fb = calloc(total, sizeof(Cell));
            for (size_t i = 0; i < total; i++) prev_fb[i].ch = 0;
            ground_y = rows - 2;
            const char *fchs = "*.+o";
            for (int i = 0; i < MAX_FLAKES; i++) {
                flakes[i].x = (float)(rand_d() * cols);
                flakes[i].y = (float)(rand_d() * ground_y);
                flakes[i].speed = 3.0f + (float)rand_d() * 4.5f;
                flakes[i].phase = (float)(rand_d() * 6.28318);
                flakes[i].ch = fchs[rand() % 4];
            }
            memset(smoke, 0, sizeof(smoke));
            char clr[48];
            int clen = snprintf(clr, sizeof(clr), "\033[48;2;%u;%u;%um\033[2J", BG.r, BG.g, BG.b);
            (void)!write(STDOUT_FILENO, clr, (size_t)clen);
        }

        if (!paused && fb && prev_fb) {
            t_elapsed += dt;
            int cabin_x = (cols > 32) ? (cols / 2 - 10) : 2;
            int cabin_y = ground_y - CABIN_H;

            /* Copos de nieve */
            for (int i = 0; i < MAX_FLAKES; i++) {
                Flake *f = &flakes[i];
                f->y += f->speed * (float)dt;
                f->x += (wind + sinf((float)t_elapsed * 1.5f + f->phase) * 1.8f) * (float)dt;
                if (f->x < 0) f->x += (float)cols;
                if (f->x >= cols) f->x -= (float)cols;
                if (f->y >= ground_y) {
                    f->y = 0.0f;
                    f->x = (float)(rand_d() * cols);
                }
            }

            /* Humo de la chimenea */
            if (now >= next_smoke && cabin_y > 2) {
                for (int i = 0; i < MAX_SMOKE; i++) {
                    if (smoke[i].active) continue;
                    smoke[i].active = true;
                    smoke[i].x = (float)(cabin_x + 15);
                    smoke[i].y = (float)(cabin_y);
                    smoke[i].vx = wind * 0.7f + (float)((rand_d() - 0.5) * 1.2);
                    smoke[i].vy = -(2.4f + (float)rand_d() * 1.4f);
                    smoke[i].age = 0.0f;
                    smoke[i].life = 2.0f + (float)rand_d() * 1.2f;
                    break;
                }
                next_smoke = now + 0.28;
            }
            for (int i = 0; i < MAX_SMOKE; i++) {
                if (!smoke[i].active) continue;
                smoke[i].age += (float)dt;
                smoke[i].x += smoke[i].vx * (float)dt;
                smoke[i].y += smoke[i].vy * (float)dt;
                if (smoke[i].age >= smoke[i].life || smoke[i].y < 0) smoke[i].active = false;
            }

            for (int i = 0; i < cols * rows; i++) fb[i] = (Cell){ ' ', BG.r, BG.g, BG.b, false };

            /* 0.5 Estrellas coloridas detrás de la aurora */
            static const Color sscol[4] = { {0xEB,0xDB,0xB2}, {0xD8,0xA6,0x57}, {0x7D,0xAE,0xA3}, {0xD3,0x86,0x9B} };
            for (int i = 0; i < 60; i++) {
                int stx = (i * 17 + 5) % cols;
                int sty = (i * 7 + 1) % (ground_y > 10 ? ground_y - 6 : 2);
                double tw = sin(t_elapsed * 1.7 + i * 1.3);
                if (tw < -0.5) continue;
                put_cell(fb, cols, rows, stx, sty, (i % 6 == 0 && tw > 0.3) ? '*' : '.', sscol[i % 4], tw > 0.4);
            }

            /* 1. Aurora boreal ondulante */
            int aur_h = (rows > 16) ? 6 : 3;
            for (int x = 0; x < cols; x++) {
                double wave = 2.0 + 1.8 * sin(x * 0.09 + t_elapsed * 0.9) + 1.1 * sin(x * 0.04 - t_elapsed * 0.5);
                int ay0 = (int)wave;
                for (int dy = 0; dy < aur_h; dy++) {
                    int y = ay0 + dy;
                    if (y < 0 || y >= ground_y - 8) continue;
                    double glow = 1.0 - (double)dy / (double)aur_h;
                    Color ac = (dy < 2) ? AQUA : ((dy < 4) ? BLUE : PURPLE);
                    if (((x + dy * 3) % 2 == 0) || glow > 0.65) {
                        Color bc = blend_c(BG, ac, 0.35 + glow * 0.55);
                        put_cell(fb, cols, rows, x, y, (dy == 0) ? '~' : ((dy < 3) ? ':' : '.'), bc, dy == 1);
                    }
                }
            }

            /* 2. Pinos nevados */
            for (int x = 4; x < cols; x += 11) {
                if (x >= cabin_x - 3 && x <= cabin_x + 22) continue;
                int th = 4 + ((x * 3) % 3);
                put_cell(fb, cols, rows, x, ground_y - 1, '|', BROWN, false);
                for (int h = 1; h < th; h++) {
                    int y = ground_y - 1 - h;
                    if (y < 2) break;
                    int w = (th - h);
                    for (int dx = -w; dx <= w; dx++) {
                        bool top_snow = (h == th - 1 || dx == -w || dx == w);
                        put_cell(fb, cols, rows, x + dx, y, top_snow ? '^' : '/', top_snow ? CREAM : ((h % 2 == 0) ? GREEN : GREEN_D), top_snow);
                    }
                }
            }

            /* 3. Cabaña con ventana cálida */
            if (cabin_y > 1) {
                for (int ry = 0; ry < CABIN_H; ry++) {
                    const char *line = CABIN[ry];
                    for (int rx = 0; line[rx] != '\0'; rx++) {
                        char ch = line[rx];
                        Color c = BROWN;
                        bool bold = false;
                        if (ry <= 3 && (ch == '/' || ch == '\\' || ch == '_')) {
                            c = CREAM; bold = true;
                        } else if (rx >= 14 && rx <= 17 && ry <= 3) {
                            c = GRAY;
                        } else if ((ry == 4 || ry == 5) && rx >= 7 && rx <= 10) {
                            c = (ch == '_' || ch == '-' || ch == '.' || ch == '|') ? YELLOW : ORANGE;
                            bold = true;
                        } else if (ch == '_') {
                            c = CREAM;
                        }
                        put_cell(fb, cols, rows, cabin_x + rx, cabin_y + ry, ch, c, bold);
                    }
                }
                /* Luz de ventana en la nieve */
                put_str(fb, cols, rows, cabin_x + 6, cabin_y + 5, "==", YELLOW, true);
                put_str(fb, cols, rows, cabin_x + 6, cabin_y + 4, "==", ORANGE, false);

                /* Muñeco de nieve colorido al lado de la cabaña */
                int smx = cabin_x - 6;
                if (smx > 2 && ground_y > 6) {
                    static const Color RED_S = { 0xEA, 0x69, 0x62 };
                    put_str(fb, cols, rows, smx,     ground_y - 4, " _ ", GRAY, false);
                    put_str(fb, cols, rows, smx,     ground_y - 3, "(o>", CREAM, true);
                    put_cell(fb, cols, rows, smx + 2, ground_y - 3, '>', ORANGE, true);
                    put_str(fb, cols, rows, smx - 1, ground_y - 2, "=(~)=", RED_S, true);
                    put_str(fb, cols, rows, smx - 1, ground_y - 1, "(___)", CREAM, false);
                }
                /* Silueta de reno tranquilo a la derecha */
                int rnx = cabin_x + 24;
                if (rnx + 8 < cols && ground_y > 5) {
                    put_str(fb, cols, rows, rnx, ground_y - 3, "\\\\//", SAND, false);
                    put_str(fb, cols, rows, rnx + 1, ground_y - 2, "o===", BROWN, true);
                    put_str(fb, cols, rows, rnx + 2, ground_y - 1, "|  |", BROWN, false);
                }
            }

            /* 4. Humo */
            for (int i = 0; i < MAX_SMOKE; i++) {
                if (!smoke[i].active) continue;
                double t = smoke[i].age / smoke[i].life;
                put_cell(fb, cols, rows, (int)smoke[i].x, (int)smoke[i].y,
                         (t < 0.35) ? 'o' : ((t < 0.7) ? '~' : '.'),
                         blend_c(SAND, BG, t * 0.88), false);
            }

            /* 5. Suelo nevado */
            for (int x = 0; x < cols; x++) {
                put_cell(fb, cols, rows, x, ground_y, (x % 5 == 0) ? '~' : '_', CREAM, false);
                if (ground_y + 1 < rows) put_cell(fb, cols, rows, x, ground_y + 1, (x % 3 == 0) ? '.' : ' ', BLUE, false);
            }

            /* 6. Nieve cayendo */
            for (int i = 0; i < MAX_FLAKES; i++) {
                Flake *f = &flakes[i];
                Color fc = (f->ch == '*') ? CREAM : ((f->ch == 'o') ? BLUE : GRAY);
                put_cell(fb, cols, rows, (int)f->x, (int)f->y, f->ch, fc, f->ch == '*');
            }

            /* Render incremental */
            out.len = 0; char tmp[64];
            int lr = -1, lg = -1, lb = -1, lbold = -1;
            int nbg = snprintf(tmp, sizeof(tmp), "\033[48;2;%u;%u;%um", BG.r, BG.g, BG.b);
            buf_append(&out, tmp, (size_t)nbg);
            for (int y = 0; y < rows; y++) {
                for (int x = 0; x < cols; x++) {
                    int idx = y * cols + x;
                    Cell *c = &fb[idx], *p = &prev_fb[idx];
                    if (c->ch == p->ch && c->r == p->r && c->g == p->g && c->b == p->b && c->bold == p->bold) continue;
                    int n = snprintf(tmp, sizeof(tmp), "\033[%d;%dH", y + 1, x + 1);
                    buf_append(&out, tmp, (size_t)n);
                    if (c->r != lr || c->g != lg || c->b != lb || (int)c->bold != lbold) {
                        n = snprintf(tmp, sizeof(tmp), "\033[%d;38;2;%u;%u;%um", c->bold ? 1 : 0, c->r, c->g, c->b);
                        buf_append(&out, tmp, (size_t)n);
                        lr = c->r; lg = c->g; lb = c->b; lbold = (int)c->bold;
                    }
                    buf_append(&out, &c->ch, 1); *p = *c;
                }
            }
            if (out.len > (size_t)nbg) (void)!write(STDOUT_FILENO, out.data, out.len);
        }
        struct timespec ts = { 0, 33000000L };
        nanosleep(&ts, NULL);
    }
    free(fb); free(prev_fb); free(out.data);
    return 0;
}
