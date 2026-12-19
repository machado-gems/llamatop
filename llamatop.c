/*
 * llamatop - a btop-style live monitor for a local Ollama server.
 *
 *   - "running"   : what `ollama ps` shows (loaded models, VRAM, CPU/GPU split)
 *   - "installed" : what `ollama list` shows
 *   - "system"    : memory / GPU offload gauges
 *   - "latency"   : live graph of API response time
 *
 * No dependencies beyond libc: it talks HTTP to Ollama over a plain socket.
 * Press 'q' to quit.
 *
 * Build:  make        Run:  ./llamatop [--host HOST:PORT] [--interval MS]
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAXM 64
#define HIST 512
#define MAXW 512
#define MAXH 200

/* ───────────────────────────── colours ───────────────────────────── */

typedef struct { unsigned char r, g, b; } Col;

static const Col C_TEXT   = {220, 223, 228};
static const Col C_DIM    = { 92,  99, 112};
static const Col C_LABEL  = {140, 150, 170};
static const Col C_EMPTY  = { 52,  57,  70};
static const Col C_CYAN   = { 86, 182, 194};
static const Col C_GREEN  = {120, 210, 120};
static const Col C_YELLOW = {229, 192, 123};
static const Col C_BLUE   = { 97, 175, 239};
static const Col C_PURPLE = {198, 120, 221};
static const Col C_RED    = {240,  95,  95};
static const Col C_ORANGE = {232, 150,  80};
static const Col C_SELBG  = { 36,  42,  60};

static Col lerp(Col a, Col b, double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    Col c = {(unsigned char)(a.r + (b.r - a.r) * t),
             (unsigned char)(a.g + (b.g - a.g) * t),
             (unsigned char)(a.b + (b.b - a.b) * t)};
    return c;
}
/* green -> yellow -> red, like btop's load meters */
static Col grad(double t) {
    Col g = {80, 220, 120}, y = {240, 210, 90}, r = {240, 80, 80};
    return t < 0.5 ? lerp(g, y, t * 2) : lerp(y, r, (t - 0.5) * 2);
}
static Col cool(double t) { return lerp(C_CYAN, C_PURPLE, t); }

/* ───────────────────────────── screen buffer ───────────────────────────── */

typedef struct {
    char ch[5];
    Col fg, bg;
    unsigned char bold, hasbg;
} Cell;

static Cell grid[MAXH][MAXW], prev[MAXH][MAXW];
static int W, H;
static const Col *BG = NULL; /* background applied to subsequent writes */
static int truecolor = 1;

static int utf8len(unsigned char c) {
    return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
}
static int ulen(const char *s) {
    int n = 0;
    while (*s) { int l = utf8len((unsigned char)*s); if ((size_t)l > strlen(s)) l = 1; s += l; n++; }
    return n;
}
static void setc(int x, int y, const char *ch, int n, Col fg, int bold) {
    if (x < 0 || y < 0 || x >= W || y >= H || x >= MAXW || y >= MAXH) return;
    Cell *c = &grid[y][x];
    memset(c->ch, 0, 5);
    memcpy(c->ch, ch, n > 4 ? 4 : n);
    c->fg = fg;
    c->bold = bold;
    if (BG) { c->bg = *BG; c->hasbg = 1; } else c->hasbg = 0;
}
static int put(int x, int y, Col fg, int bold, const char *s) {
    while (*s) {
        int n = utf8len((unsigned char)*s);
        if ((size_t)n > strlen(s)) n = 1;
        setc(x++, y, s, n, fg, bold);
        s += n;
    }
    return x;
}
static int putf(int x, int y, Col fg, int bold, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return put(x, y, fg, bold, buf);
}
/* draw within a fixed-width field, truncating with an ellipsis */
static void putfit(int x, int y, int w, Col fg, int bold, int right, const char *s) {
    if (w <= 0) return;
    int l = ulen(s);
    if (l > w) {
        char tmp[600];
        const char *p = s;
        int i = 0;
        while (i < w - 1 && *p) { p += utf8len((unsigned char)*p); i++; }
        size_t nb = (size_t)(p - s);
        if (nb > 590) nb = 590;
        memcpy(tmp, s, nb);
        strcpy(tmp + nb, "…");
        put(x, y, fg, bold, tmp);
        return;
    }
    put(right ? x + w - l : x, y, fg, bold, s);
}
static void fillrow(int x, int y, int w, const Col *bg) {
    const Col *old = BG;
    BG = bg;
    for (int i = 0; i < w; i++) setc(x + i, y, " ", 1, C_TEXT, 0);
    BG = old;
}

/* rounded btop-style box:  ╭─┤title├──────┤sub├─╮ */
static void box(int x, int y, int w, int h, Col bc, const char *title, Col tc, const char *sub) {
    if (w < 4 || h < 2) return;
    put(x, y, bc, 0, "╭");
    for (int i = 1; i < w - 1; i++) put(x + i, y, bc, 0, "─");
    put(x + w - 1, y, bc, 0, "╮");
    for (int j = 1; j < h - 1; j++) { put(x, y + j, bc, 0, "│"); put(x + w - 1, y + j, bc, 0, "│"); }
    put(x, y + h - 1, bc, 0, "╰");
    for (int i = 1; i < w - 1; i++) put(x + i, y + h - 1, bc, 0, "─");
    put(x + w - 1, y + h - 1, bc, 0, "╯");
    int tend = x + 2;
    if (title && *title) {
        put(x + 2, y, bc, 0, "┤");
        int e = put(x + 3, y, tc, 1, title);
        put(e, y, bc, 0, "├");
        tend = e + 1;
    }
    if (sub && *sub) {
        int l = ulen(sub);
        int sx = x + w - l - 4;
        if (sx > tend) {
            put(sx, y, bc, 0, "┤");
            put(sx + 1, y, C_LABEL, 0, sub);
            put(sx + 1 + l, y, bc, 0, "├");
        }
    }
}

static void bar(int x, int y, int w, double f, int mode) {
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    int fill = (int)(f * w + 0.5);
    for (int i = 0; i < w; i++) {
        if (i < fill) {
            double t = w > 1 ? (double)i / (w - 1) : 0;
            put(x + i, y, mode == 0 ? grad(t) : cool(t), 0, "█");
        } else put(x + i, y, C_EMPTY, 0, "░");
    }
}
/* GPU/CPU split bar for `ollama ps` */
static void splitbar(int x, int y, int w, double gpu) {
    int g = (int)(gpu * w + 0.5);
    for (int i = 0; i < w; i++) put(x + i, y, i < g ? C_GREEN : C_ORANGE, 0, i < g ? "█" : "▒");
}

static void graph(int x, int y, int w, int h, const double *hist, int n, double maxv) {
    static const char *blocks[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    for (int c = 0; c < w; c++) {
        int idx = n - w + c;
        if (idx < 0) {
            put(x + c, y + h - 1, C_EMPTY, 0, "·");
            continue;
        }
        int lv = (int)(hist[idx] / maxv * h * 8 + 0.5);
        if (lv < 1) lv = 1;
        for (int r = 0; r < h; r++) {
            int fill = lv - r * 8;
            if (fill <= 0) break;
            Col col = grad((r + 0.5) / h);
            put(x + c, y + h - 1 - r, col, 0, fill >= 8 ? "█" : blocks[fill - 1]);
        }
    }
}

/* ───────────────────────────── Ollama data ───────────────────────────── */

typedef struct {
    char name[96], family[24], params[16], quant[16];
    long long size, vram, ctx;
    time_t modified, expires;
    int has_expires;
} Model;

typedef struct {
    Model run[MAXM], avail[MAXM];
    int nrun, navail, online;
    char version[32], err[200];
    double lat, hist[HIST];
    int nhist;
    double updated_ms;
} State;

static State st;
static char g_host[256] = "127.0.0.1", g_port[16] = "11434";

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static char *http_get(const char *path, double *ms, char *err, size_t errsz) {
    struct addrinfo hints, *res, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(g_host, g_port, &hints, &res);
    if (rc) { snprintf(err, errsz, "cannot resolve %.100s (%.60s)", g_host, gai_strerror(rc)); return NULL; }
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = {2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) { snprintf(err, errsz, "connection refused at %.120s:%.10s", g_host, g_port); return NULL; }

    double t0 = mono_ms();
    char req[512];
    int rl = snprintf(req, sizeof req,
                      "GET %s HTTP/1.0\r\nHost: %s:%s\r\nUser-Agent: llamatop\r\n"
                      "Accept: application/json\r\nConnection: close\r\n\r\n",
                      path, g_host, g_port);
    if (send(fd, req, rl, 0) != rl) { close(fd); snprintf(err, errsz, "send failed"); return NULL; }

    size_t cap = 8192, len = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (len + 4096 + 1 > cap) {
            if (cap > (8u << 20)) break;
            cap *= 2;
            buf = realloc(buf, cap);
        }
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = 0;
    if (ms) *ms = mono_ms() - t0;

    int code = 0;
    if (len < 12 || sscanf(buf, "HTTP/%*d.%*d %d", &code) != 1 || code != 200) {
        snprintf(err, errsz, "bad HTTP response (%d) from %s", code, path);
        free(buf);
        return NULL;
    }
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); snprintf(err, errsz, "malformed response"); return NULL; }
    body += 4;
    memmove(buf, body, strlen(body) + 1);
    return buf;
}

/* ── minimal JSON helpers (enough for Ollama's flat-ish responses) ── */

static const char *find_key(const char *s, const char *e, const char *key) {
    char pat[64];
    int pl = snprintf(pat, sizeof pat, "\"%s\"", key);
    for (const char *p = s; p < e && (p = memmem(p, (size_t)(e - p), pat, (size_t)pl)); p += pl) {
        const char *q = p + pl;
        while (q < e && isspace((unsigned char)*q)) q++;
        if (q < e && *q == ':') {
            q++;
            while (q < e && isspace((unsigned char)*q)) q++;
            return q;
        }
    }
    return NULL;
}
static int get_str(const char *s, const char *e, const char *key, char *dst, size_t n) {
    const char *q = find_key(s, e, key);
    dst[0] = 0;
    if (!q || *q != '"') return 0;
    q++;
    size_t i = 0;
    while (q < e && *q != '"' && i + 1 < n) {
        if (*q == '\\' && q + 1 < e) q++;
        dst[i++] = *q++;
    }
    dst[i] = 0;
    return 1;
}
static long long get_num(const char *s, const char *e, const char *key) {
    const char *q = find_key(s, e, key);
    return (q && (isdigit((unsigned char)*q) || *q == '-')) ? strtoll(q, NULL, 10) : 0;
}
static time_t parse_time(const char *s) {
    int Y, M, D, h, m, sec;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    const char *p = s + 19;
    if (*p == '.') { p++; while (isdigit((unsigned char)*p)) p++; }
    long off = 0;
    if (*p == '+' || *p == '-') {
        int oh = 0, om = 0;
        sscanf(p + 1, "%d:%d", &oh, &om);
        off = (*p == '-' ? -1 : 1) * (oh * 3600L + om * 60L);
    }
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
    tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = sec;
    return timegm(&tm) - off;
}

static int parse_models(const char *body, Model *out, int max) {
    const char *p = strstr(body, "\"models\"");
    if (!p || !(p = strchr(p, '['))) return 0;
    p++;
    int n = 0;
    while (*p && n < max) {
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        const char *s = p;
        int depth = 0, instr = 0;
        for (; *p; p++) {
            if (instr) { if (*p == '\\' && p[1]) p++; else if (*p == '"') instr = 0; }
            else if (*p == '"') instr = 1;
            else if (*p == '{') depth++;
            else if (*p == '}' && --depth == 0) { p++; break; }
        }
        const char *e = p;
        Model *m = &out[n++];
        memset(m, 0, sizeof *m);
        char t[64];
        get_str(s, e, "name", m->name, sizeof m->name);
        if (!m->name[0]) get_str(s, e, "model", m->name, sizeof m->name);
        get_str(s, e, "family", m->family, sizeof m->family);
        get_str(s, e, "parameter_size", m->params, sizeof m->params);
        get_str(s, e, "quantization_level", m->quant, sizeof m->quant);
        m->size = get_num(s, e, "size");
        m->vram = get_num(s, e, "size_vram");
        m->ctx = get_num(s, e, "context_length");
        if (get_str(s, e, "modified_at", t, sizeof t)) m->modified = parse_time(t);
        if (get_str(s, e, "expires_at", t, sizeof t)) { m->expires = parse_time(t); m->has_expires = 1; }
    }
    return n;
}

static void fetch_all(void) {
    static int tick = 0;
    double ms = 0;
    char err[200] = "";
    char *b = http_get("/api/ps", &ms, err, sizeof err);
    if (!b) {
        st.online = 0;
        st.nrun = st.navail = 0;
        snprintf(st.err, sizeof st.err, "%s", err);
        st.updated_ms = mono_ms();
        st.version[0] = 0;
        return;
    }
    st.nrun = parse_models(b, st.run, MAXM);
    free(b);
    if ((b = http_get("/api/tags", NULL, err, sizeof err))) {
        st.navail = parse_models(b, st.avail, MAXM);
        free(b);
    }
    if (!st.version[0] || ++tick % 30 == 0) {
        if ((b = http_get("/api/version", NULL, err, sizeof err))) {
            get_str(b, b + strlen(b), "version", st.version, sizeof st.version);
            free(b);
        }
    }
    st.online = 1;
    st.err[0] = 0;
    st.lat = ms;
    if (st.nhist == HIST) { memmove(st.hist, st.hist + 1, sizeof(double) * (HIST - 1)); st.nhist--; }
    st.hist[st.nhist++] = ms;
    st.updated_ms = mono_ms();
}

/* ───────────────────────────── formatting ───────────────────────────── */

static void fmt_bytes(char *o, size_t n, long long b) {
    static const char *u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1000 && i < 4) { v /= 1000; i++; }
    if (i == 0) snprintf(o, n, "%lld B", b);
    else snprintf(o, n, "%.1f %s", v, u[i]);
}
static void fmt_ago(char *o, size_t n, time_t t) {
    if (!t) { snprintf(o, n, "-"); return; }
    long s = (long)(time(NULL) - t);
    if (s < 0) s = 0;
    if (s < 60) snprintf(o, n, "%lds ago", s);
    else if (s < 3600) snprintf(o, n, "%ldm ago", s / 60);
    else if (s < 86400) snprintf(o, n, "%ldh ago", s / 3600);
    else if (s < 86400L * 60) snprintf(o, n, "%ldd ago", s / 86400);
    else if (s < 86400L * 730) snprintf(o, n, "%ldmo ago", s / (86400L * 30));
    else snprintf(o, n, "%ldy ago", s / (86400L * 365));
}
static void fmt_until(char *o, size_t n, const Model *m) {
    if (!m->has_expires) { snprintf(o, n, "-"); return; }
    time_t now = time(NULL);
    if (m->expires < 946684800 || m->expires > now + 315360000L) { snprintf(o, n, "forever"); return; }
    long s = (long)(m->expires - now);
    if (s <= 0) snprintf(o, n, "unloading");
    else if (s < 60) snprintf(o, n, "%lds", s);
    else if (s < 3600) snprintf(o, n, "%ldm %02lds", s / 60, s % 60);
    else if (s < 86400) snprintf(o, n, "%ldh %02ldm", s / 3600, (s % 3600) / 60);
    else snprintf(o, n, "%ldd", s / 86400);
}
static int is_loaded(const char *name) {
    for (int i = 0; i < st.nrun; i++) if (!strcmp(st.run[i].name, name)) return 1;
    return 0;
}

/* ───────────────────────────── table helper ───────────────────────────── */

typedef struct { const char *title; int w, on, right, x; } Colm;

static void layout_cols(Colm *c, int n, int x0, int inner) {
    int fixed = 0, cnt = 1;
    for (int i = 1; i < n; i++) if (c[i].on) { fixed += c[i].w; cnt++; }
    c[0].w = inner - fixed - (cnt - 1) * 2;
    if (c[0].w < 8) c[0].w = 8;
    int x = x0;
    for (int i = 0; i < n; i++) if (c[i].on) { c[i].x = x; x += c[i].w + 2; }
}
static void header_row(Colm *c, int n, int y) {
    for (int i = 0; i < n; i++) if (c[i].on) putfit(c[i].x, y, c[i].w, C_LABEL, 1, c[i].right, c[i].title);
}
static void center_msg(int x, int y, int w, int h, const char *msg, Col col) {
    int l = ulen(msg);
    put(x + (w - l) / 2, y + h / 2, col, 0, msg);
}

/* ───────────────────────────── drawing ───────────────────────────── */

static int sel = 0, scroll_off = 0, interval_idx = 2;
static const int intervals[] = {250, 500, 1000, 2000, 5000};

static void draw_header(void) {
    box(0, 0, W, 3, C_CYAN, "llamatop", C_CYAN, NULL);
    const char *t = "llamatop";
    int n = (int)strlen(t);
    for (int i = 0; i < n; i++) {
        char c[2] = {t[i], 0};
        put(3 + i, 0, lerp(C_CYAN, C_PURPLE, (double)i / (n - 1)), 1, c);
    }
    static const char *spin[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    int x = 2;
    put(x, 1, C_CYAN, 0, spin[(long)(mono_ms() / 80) % 10]);
    x += 2;
    if (st.online) x = put(x, 1, C_GREEN, 1, "● ONLINE");
    else x = put(x, 1, C_RED, 1, "● OFFLINE");
    x = putf(x + 2, 1, C_TEXT, 0, "%s:%s", g_host, g_port);
    if (st.online && st.version[0]) x = putf(x + 2, 1, C_DIM, 0, "v%s", st.version);

    char right[96];
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char clock_s[16];
    strftime(clock_s, sizeof clock_s, "%H:%M:%S", &lt);
    if (st.online) snprintf(right, sizeof right, "ping %.0f ms  │  %s", st.lat, clock_s);
    else snprintf(right, sizeof right, "%s", clock_s);
    int rl = ulen(right);
    put(W - 2 - rl, 1, C_LABEL, 0, right);

    if (!st.online) {
        int avail = W - 2 - rl - x - 4;
        putfit(x + 3, 1, avail, C_RED, 0, 0, st.err);
    }
}

static void draw_system(int x, int y, int w, int h) {
    box(x, y, w, h, C_GREEN, "system", C_GREEN, NULL);
    if (!st.online) { center_msg(x, y, w, h, "waiting for ollama…", C_DIM); return; }
    long long tot = 0, vr = 0, disk = 0;
    for (int i = 0; i < st.nrun; i++) { tot += st.run[i].size; vr += st.run[i].vram; }
    for (int i = 0; i < st.navail; i++) disk += st.avail[i].size;
    long long ram = (long long)sysconf(_SC_PHYS_PAGES) * (long long)sysconf(_SC_PAGESIZE);

    int ix = x + 2, iw = w - 4, lw = 8, r = y + 1;
    char a[40], b[40];

    put(ix, r, C_LABEL, 0, "loaded");
    putf(ix + lw, r, C_TEXT, 1, "%d", st.nrun);
    putf(ix + lw + 3, r, C_DIM, 0, "running · %d installed", st.navail);
    r++;

    fmt_bytes(a, sizeof a, tot);
    fmt_bytes(b, sizeof b, ram);
    char val[128];
    snprintf(val, sizeof val, "%s / %s", a, b);
    int vw = ulen(val);
    int bw = iw - lw - vw - 1;
    if (bw < 4) bw = 4;
    put(ix, r, C_LABEL, 0, "memory");
    bar(ix + lw, r, bw, ram ? (double)tot / (double)ram : 0, 0);
    put(ix + lw + bw + 1, r, C_TEXT, 0, val);
    r++;

    double gf = tot ? (double)vr / (double)tot : 0;
    fmt_bytes(a, sizeof a, vr);
    snprintf(val, sizeof val, "%d%% · %s VRAM", (int)(gf * 100 + 0.5), a);
    vw = ulen(val);
    bw = iw - lw - vw - 1;
    if (bw < 4) bw = 4;
    put(ix, r, C_LABEL, 0, "gpu");
    bar(ix + lw, r, bw, gf, 1);
    put(ix + lw + bw + 1, r, C_TEXT, 0, val);
    r++;

    fmt_bytes(a, sizeof a, disk);
    put(ix, r, C_LABEL, 0, "disk");
    putf(ix + lw, r, C_TEXT, 0, "%s", a);
    putf(ix + lw + (int)strlen(a) + 1, r, C_DIM, 0, "across %d models", st.navail);
}

static void draw_latency(int x, int y, int w, int h) {
    char sub[48];
    snprintf(sub, sizeof sub, "GET /api/ps");
    box(x, y, w, h, C_PURPLE, "latency", C_PURPLE, sub);
    if (!st.online) { center_msg(x, y, w, h, "no data", C_DIM); return; }
    int iw = w - 4, n = st.nhist;
    double mx = 5, sum = 0;
    int from = n > iw ? n - iw : 0;
    for (int i = from; i < n; i++) { if (st.hist[i] > mx) mx = st.hist[i]; sum += st.hist[i]; }
    double avg = n > from ? sum / (n - from) : 0;
    int cx = x + 2;
    cx = put(cx, y + 1, C_LABEL, 0, "now ");
    cx = putf(cx, y + 1, grad(st.lat / (mx * 1.2)), 1, "%.0f ms", st.lat);
    cx = put(cx, y + 1, C_LABEL, 0, "   avg ");
    cx = putf(cx, y + 1, C_TEXT, 0, "%.0f ms", avg);
    cx = put(cx, y + 1, C_LABEL, 0, "   max ");
    putf(cx, y + 1, C_TEXT, 0, "%.0f ms", mx);
    graph(x + 2, y + 2, iw, h - 3, st.hist, n, mx * 1.05);
}

static void draw_running(int x, int y, int w, int h) {
    char sub[48];
    snprintf(sub, sizeof sub, "ollama ps · %d", st.nrun);
    box(x, y, w, h, C_YELLOW, "running", C_YELLOW, sub);
    if (!st.online) { center_msg(x, y, w, h, "waiting for ollama…", C_DIM); return; }
    if (!st.nrun) {
        center_msg(x, y, w, h, "no models loaded — start one with:  ollama run <model>", C_DIM);
        return;
    }
    int inner = w - 4;
    Colm c[] = {{"MODEL", 0, 1, 0, 0},       {"SIZE", 8, 1, 1, 0},
                {"VRAM", 8, 1, 1, 0},        {"PROCESSOR", 19, 1, 0, 0},
                {"CTX", 6, inner >= 70, 1, 0}, {"PARAMS", 7, inner >= 84, 1, 0},
                {"QUANT", 8, inner >= 92, 0, 0}, {"UNLOADS", 9, 1, 1, 0}};
    int nc = 8;
    layout_cols(c, nc, x + 2, inner);
    header_row(c, nc, y + 1);
    int rows = h - 3;
    for (int i = 0; i < st.nrun && i < rows; i++) {
        int ry = y + 2 + i;
        if (i == rows - 1 && st.nrun > rows) {
            putf(c[0].x, ry, C_DIM, 0, "… +%d more", st.nrun - rows + 1);
            break;
        }
        const Model *m = &st.run[i];
        char s[64];
        put(c[0].x, ry, C_GREEN, 1, "▶");
        putfit(c[0].x + 2, ry, c[0].w - 2, C_TEXT, 1, 0, m->name);
        fmt_bytes(s, sizeof s, m->size);
        putfit(c[1].x, ry, c[1].w, C_TEXT, 0, 1, s);
        fmt_bytes(s, sizeof s, m->vram);
        putfit(c[2].x, ry, c[2].w, C_TEXT, 0, 1, s);

        double gf = m->size ? (double)m->vram / (double)m->size : 0;
        if (gf > 1) gf = 1;
        splitbar(c[3].x, ry, 10, gf);
        int pct = (int)(gf * 100 + 0.5);
        if (pct >= 50) snprintf(s, sizeof s, "%d%% GPU", pct);
        else snprintf(s, sizeof s, "%d%% CPU", 100 - pct);
        put(c[3].x + 11, ry, pct >= 50 ? C_GREEN : C_ORANGE, 0, s);

        if (c[4].on) {
            if (m->ctx) snprintf(s, sizeof s, "%lldk", m->ctx >= 1024 ? m->ctx / 1024 : 0);
            else snprintf(s, sizeof s, "-");
            if (m->ctx && m->ctx < 1024) snprintf(s, sizeof s, "%lld", m->ctx);
            putfit(c[4].x, ry, c[4].w, C_TEXT, 0, 1, s);
        }
        if (c[5].on) putfit(c[5].x, ry, c[5].w, C_BLUE, 0, 1, m->params);
        if (c[6].on) putfit(c[6].x, ry, c[6].w, C_PURPLE, 0, 0, m->quant);
        fmt_until(s, sizeof s, m);
        putfit(c[7].x, ry, c[7].w, C_YELLOW, 0, 1, s);
    }
}

static void draw_installed(int x, int y, int w, int h) {
    char sub[48];
    snprintf(sub, sizeof sub, "ollama list · %d", st.navail);
    box(x, y, w, h, C_BLUE, "installed", C_BLUE, sub);
    if (!st.online) { center_msg(x, y, w, h, "waiting for ollama…", C_DIM); return; }
    if (!st.navail) { center_msg(x, y, w, h, "no models installed — try:  ollama pull llama3.2", C_DIM); return; }

    int inner = w - 4;
    Colm c[] = {{"MODEL", 0, 1, 0, 0},         {"SIZE", 8, 1, 1, 0},
                {"", 10, inner >= 62, 0, 0},   {"PARAMS", 7, inner >= 72, 1, 0},
                {"QUANT", 8, inner >= 86, 0, 0}, {"FAMILY", 10, inner >= 100, 0, 0},
                {"MODIFIED", 10, 1, 1, 0},     {"STATE", 8, 1, 0, 0}};
    int nc = 8;
    layout_cols(c, nc, x + 2, inner);
    header_row(c, nc, y + 1);

    int vis = h - 3;
    if (sel >= st.navail) sel = st.navail - 1;
    if (sel < 0) sel = 0;
    if (sel < scroll_off) scroll_off = sel;
    if (sel >= scroll_off + vis) scroll_off = sel - vis + 1;
    if (scroll_off < 0) scroll_off = 0;

    long long maxsz = 1;
    for (int i = 0; i < st.navail; i++) if (st.avail[i].size > maxsz) maxsz = st.avail[i].size;

    for (int i = 0; i < vis && scroll_off + i < st.navail; i++) {
        int idx = scroll_off + i, ry = y + 2 + i;
        const Model *m = &st.avail[idx];
        int loaded = is_loaded(m->name);
        if (idx == sel) { fillrow(x + 1, ry, w - 2, &C_SELBG); BG = &C_SELBG; put(x + 1, ry, C_BLUE, 1, "▌"); }
        char s[64];
        putfit(c[0].x, ry, c[0].w, loaded ? C_GREEN : C_TEXT, loaded, 0, m->name);
        fmt_bytes(s, sizeof s, m->size);
        putfit(c[1].x, ry, c[1].w, C_TEXT, 0, 1, s);
        if (c[2].on) bar(c[2].x, ry, c[2].w, (double)m->size / (double)maxsz, 1);
        if (c[3].on) putfit(c[3].x, ry, c[3].w, C_BLUE, 0, 1, m->params);
        if (c[4].on) putfit(c[4].x, ry, c[4].w, C_PURPLE, 0, 0, m->quant);
        if (c[5].on) putfit(c[5].x, ry, c[5].w, C_LABEL, 0, 0, m->family);
        fmt_ago(s, sizeof s, m->modified);
        putfit(c[6].x, ry, c[6].w, C_LABEL, 0, 1, s);
        if (loaded) putfit(c[7].x, ry, c[7].w, C_GREEN, 1, 0, "● loaded");
        BG = NULL;
    }

    if (st.navail > vis) { /* scrollbar on the right border */
        int th = vis * vis / st.navail;
        if (th < 1) th = 1;
        int tp = (vis - th) * scroll_off / (st.navail - vis);
        for (int i = 0; i < vis; i++) put(x + w - 1, y + 2 + i, i >= tp && i < tp + th ? C_BLUE : C_EMPTY, 0, "┃");
    }
}

static void keyhint(int *x, int y, const char *k, const char *label) {
    *x = put(*x, y, C_CYAN, 1, k);
    *x = put(*x, y, C_LABEL, 0, label);
}

static void draw_footer(void) {
    int y = H - 1, x = 1;
    keyhint(&x, y, "q", " quit   ");
    keyhint(&x, y, "r", " refresh   ");
    keyhint(&x, y, "↑↓/jk", " scroll   ");
    keyhint(&x, y, "+/-", " interval   ");
    char r[64];
    snprintf(r, sizeof r, "every %.2gs · updated %.1fs ago", intervals[interval_idx] / 1000.0,
             (mono_ms() - st.updated_ms) / 1000.0);
    put(W - 1 - ulen(r), y, C_DIM, 0, r);
}

static void draw_frame(void) {
    for (int y = 0; y < H && y < MAXH; y++) memset(grid[y], 0, sizeof(Cell) * (size_t)(W < MAXW ? W : MAXW));
    if (W < 60 || H < 16) {
        center_msg(0, 0, W, H, "terminal too small — resize or press q", C_YELLOW);
        return;
    }
    draw_header();
    int y = 3;
    int avail_h = H - 1 - y;
    if (H >= 30) {
        int lw = W * 45 / 100;
        if (lw < 36) lw = 36;
        draw_system(0, y, lw, 6);
        draw_latency(lw, y, W - lw, 6);
        y += 6;
        avail_h -= 6;
    }
    int rh = st.nrun + 4;
    if (rh < 5) rh = 5;
    if (rh > avail_h * 45 / 100) rh = avail_h * 45 / 100;
    if (rh < 5) rh = 5;
    int ih = avail_h - rh;
    if (ih < 5) { ih = 5; rh = avail_h - ih; }
    draw_running(0, y, W, rh);
    draw_installed(0, y + rh, W, ih);
    draw_footer();
}

/* ───────────────────────────── terminal output ───────────────────────────── */

static int rgb256(Col c) {
    if (c.r == c.g && c.g == c.b) {
        if (c.r < 8) return 16;
        if (c.r > 248) return 231;
        return 232 + (c.r - 8) * 24 / 247;
    }
    return 16 + 36 * (c.r * 5 / 255) + 6 * (c.g * 5 / 255) + (c.b * 5 / 255);
}
static int sgr(char *o, Col fg, int bold, const Col *bg) {
    int n = sprintf(o, "\033[0%s", bold ? ";1" : "");
    if (truecolor) n += sprintf(o + n, ";38;2;%d;%d;%d", fg.r, fg.g, fg.b);
    else n += sprintf(o + n, ";38;5;%d", rgb256(fg));
    if (bg) {
        if (truecolor) n += sprintf(o + n, ";48;2;%d;%d;%d", bg->r, bg->g, bg->b);
        else n += sprintf(o + n, ";48;5;%d", rgb256(*bg));
    }
    o[n++] = 'm';
    return n;
}

static void flush_frame(int force) {
    static char out[1 << 20];
    size_t n = 0;
    for (int y = 0; y < H && y < MAXH; y++) {
        size_t rowbytes = sizeof(Cell) * (size_t)(W < MAXW ? W : MAXW);
        if (!force && memcmp(grid[y], prev[y], rowbytes) == 0) continue;
        if (n > sizeof out - 60000) { if (write(1, out, n) < 0) {} n = 0; }
        n += (size_t)sprintf(out + n, "\033[%d;1H", y + 1);
        Col lf = {0, 0, 0};
        int lb = 0, lbg = 0, have = 0;
        Col lbc = {0, 0, 0};
        for (int x = 0; x < W && x < MAXW; x++) {
            const Cell *c = &grid[y][x];
            int blank = c->ch[0] == 0;
            Col fg = c->fg;
            int bold = c->bold;
            if (blank && !c->hasbg) { fg = lf; bold = lb; }
            int need = !have || bold != lb || fg.r != lf.r || fg.g != lf.g || fg.b != lf.b ||
                       c->hasbg != lbg || (c->hasbg && (c->bg.r != lbc.r || c->bg.g != lbc.g || c->bg.b != lbc.b));
            if (blank && !c->hasbg && have && !lbg) need = 0;
            if (need) {
                n += (size_t)sgr(out + n, fg, bold, c->hasbg ? &c->bg : NULL);
                lf = fg; lb = bold; lbg = c->hasbg; lbc = c->bg; have = 1;
            }
            if (blank) out[n++] = ' ';
            else { size_t l = strlen(c->ch); memcpy(out + n, c->ch, l); n += l; }
        }
        memcpy(out + n, "\033[0m", 4);
        n += 4;
    }
    if (n && write(1, out, n) < 0) {}
    memcpy(prev, grid, sizeof grid);
}

/* ───────────────────────────── terminal setup / input ───────────────────────────── */

static struct termios orig_tio;
static int tio_saved = 0;
static volatile sig_atomic_t quit_flag = 0, resized = 1;

static void restore_term(void) {
    if (tio_saved) {
        const char *s = "\033[0m\033[?25h\033[?1049l";
        if (write(1, s, strlen(s)) < 0) {}
        tcsetattr(0, TCSANOW, &orig_tio);
        tio_saved = 0;
    }
}
static void on_sig(int s) { (void)s; quit_flag = 1; }
static void on_winch(int s) { (void)s; resized = 1; }

static int refresh_now = 0;

static void handle_input(void) {
    unsigned char b[64];
    ssize_t n = read(0, b, sizeof b);
    for (ssize_t i = 0; i < n; i++) {
        unsigned char k = b[i];
        if (k == 'q' || k == 'Q' || k == 3) quit_flag = 1;
        else if (k == 'r' || k == 'R') refresh_now = 1;
        else if (k == 'j') sel++;
        else if (k == 'k') sel--;
        else if (k == 'g') sel = 0;
        else if (k == 'G') sel = MAXM;
        else if (k == '+' || k == '=') { if (interval_idx > 0) interval_idx--; }
        else if (k == '-' || k == '_') { if (interval_idx < 4) interval_idx++; }
        else if (k == 27 && i + 2 < n && (b[i + 1] == '[' || b[i + 1] == 'O')) {
            unsigned char c = b[i + 2];
            i += 2;
            if (c == 'A') sel--;
            else if (c == 'B') sel++;
            else if (c == 'H') sel = 0;
            else if (c == 'F') sel = MAXM;
            else if ((c == '5' || c == '6') && i + 1 < n && b[i + 1] == '~') { sel += c == '6' ? 10 : -10; i++; }
            else if ((c == '1' || c == '4') && i + 1 < n && b[i + 1] == '~') { sel = c == '1' ? 0 : MAXM; i++; }
        }
    }
    if (sel < 0) sel = 0;
}

static void usage(void) {
    printf("llamatop - btop-style live monitor for a local Ollama server\n\n"
           "usage: llamatop [--host HOST[:PORT]] [--interval MS]\n\n"
           "  --host      Ollama address (default: $OLLAMA_HOST or 127.0.0.1:11434)\n"
           "  --interval  refresh interval in ms (default 1000)\n\n"
           "keys: q quit | r refresh | up/down j/k scroll | +/- change interval\n");
}

static void parse_host(const char *h) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", h);
    char *p = buf;
    if (!strncmp(p, "http://", 7)) p += 7;
    else if (!strncmp(p, "https://", 8)) p += 8;
    char *slash = strchr(p, '/');
    if (slash) *slash = 0;
    char *colon = strrchr(p, ':');
    if (colon && !strchr(colon, ']')) { *colon = 0; snprintf(g_port, sizeof g_port, "%s", colon + 1); }
    if (*p) snprintf(g_host, sizeof g_host, "%s", p);
    if (!strcmp(g_host, "0.0.0.0")) snprintf(g_host, sizeof g_host, "127.0.0.1");
}

int main(int argc, char **argv) {
    const char *env = getenv("OLLAMA_HOST");
    if (env && *env) parse_host(env);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(); return 0; }
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) parse_host(argv[++i]);
        else if ((!strcmp(argv[i], "--interval") || !strcmp(argv[i], "-i")) && i + 1 < argc) {
            int v = atoi(argv[++i]), best = 2;
            for (int k = 0; k < 5; k++)
                if (abs(intervals[k] - v) < abs(intervals[best] - v)) best = k;
            interval_idx = best;
        } else { usage(); return 1; }
    }
    if (!isatty(0) || !isatty(1)) { fprintf(stderr, "llamatop needs an interactive terminal\n"); return 1; }

    const char *ct = getenv("COLORTERM"), *tm = getenv("TERM");
    truecolor = (ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) || (tm && strstr(tm, "direct"));
    if (getenv("LLAMATOP_TRUECOLOR")) truecolor = 1;
    if (!ct && !getenv("LLAMATOP_256")) truecolor = 1; /* most modern terminals; override with LLAMATOP_256=1 */
    if (getenv("LLAMATOP_256")) truecolor = 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    tcgetattr(0, &orig_tio);
    tio_saved = 1;
    atexit(restore_term);
    struct termios raw = orig_tio;
    raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &raw);
    if (write(1, "\033[?1049h\033[?25l\033[2J", 19) < 0) {}

    double next_fetch = 0;
    while (!quit_flag) {
        double now = mono_ms();
        if (refresh_now || now >= next_fetch) {
            fetch_all();
            refresh_now = 0;
            next_fetch = mono_ms() + intervals[interval_idx];
        }
        struct winsize ws;
        if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
            int nw = ws.ws_col > MAXW ? MAXW : ws.ws_col, nh = ws.ws_row > MAXH ? MAXH : ws.ws_row;
            if (nw != W || nh != H) { W = nw; H = nh; resized = 1; }
        }
        draw_frame();
        flush_frame(resized);
        resized = 0;

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(0, &fds);
        struct timeval tv = {0, 100000};
        if (select(1, &fds, NULL, NULL, &tv) > 0) handle_input();
    }
    return 0;
}
