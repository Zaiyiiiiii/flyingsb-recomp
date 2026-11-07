/* 画面叠加信息（"遊戲設定"里可开关，见 hooks.c）：画在呈现缓冲上，不改游戏自己的画面和状态。
 *
 * 寶物雷達：地图行走时显示本图宝箱 剩余/总数。
 *   宝箱是静态表 0x64F9D8（每项 10 字节，按地图号排序），进地图时游戏把本图的宝箱登记到 0x80F750
 *   （每项 8 字节：宝箱号、精灵对象），个数在 0x80F9D0；打开过的宝箱在 0x80F950 起的 1024 位图里置位
 *   （存档里也存这张位图，游戏自带的调试显示 "BOX : %4d/1023" 数的就是它）。
 *
 * 戰鬥時序：战斗中显示接下来的行动顺序。规则取自原版（0x4A432C 选人，0x4A4108 涨行动值）：
 *   每个单位有行动值，挑行动值 >= 20 的最大者行动（我方先比、敌方后比，相等时后比到的赢），行动后减 20；
 *   没人够 20 时全体行动值加上各自速度（倒下/无法行动的不加，敌方还清零；"遲緩"状态 0x100 只加 3/4）。
 *   这里拿当前的行动值照这个规则往后推几步。少数角色带随机加速的道具（原版取 0..2×速度 的随机数），按平均值算。 */
#include "host.h"
#include "gdi.h"
#include <string.h>

#define MODE          0x868ABCu   /* 游戏模式：3 地图行走，9 战斗 */
#define MODE_FIELD    3
#define MODE_BATTLE   9

#define BOX_LIST      0x80F750u
#define BOX_COUNT     0x80F9D0u
#define BOX_BITS      0x80F950u

#define PARTY_N       0x867E84u   /* 参战的我方人数 */
#define PARTY_IDS     0x654D54u   /* 每个参战位置对应的角色号 */
#define CHAR_BASE     0x689D50u   /* 角色记录，每个 0xBC 字节 */
#define CHAR_SIZE     0xBCu
#define ENEMY_N       0x7DA59Cu
#define ENEMY_BASE    0x86ADA0u   /* 敌方单位，每个 0x24 字节 */
#define ENEMY_SIZE    0x24u
#define ETYPE_BASE    0x68C000u   /* 敌人种类表，每个 0x7C 字节 */
#define ETYPE_SIZE    0x7Cu
#define BTL_STATE     0x7D9DD0u   /* 0 等待 1 涨行动值 2 有人在行动 */
#define BTL_SUB       0x7D9DCCu
#define BTL_ACTOR     0x7D9908u   /* 当前行动者（我方是参战位置号，敌方是单位号） */

#define BLOCKED       0x600A00u   /* 倒下/石化/麻痹等：不能行动 */
#define SLOWED        0x100u
#define ACT_COST      20

#define MAX_UNITS     40
#define SHOW_NEXT     6

static uint32_t rd(uint32_t a) { return rt_rd32(g_mem, a); }

/* ---------------------------------------------------------------- 绘制辅助 */
typedef struct { uint32_t *buf; int w, h; } Canvas;

static void shade(Canvas *c, int l, int t, int r, int b) {   /* 半透明黑底 */
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > c->w) r = c->w;
    if (b > c->h) b = c->h;
    for (int y = t; y < b; y++) {
        uint32_t *row = c->buf + (size_t)y * (size_t)c->w;
        for (int x = l; x < r; x++) row[x] = (row[x] >> 1 & 0x7F7F7F) >> 1 & 0x3F3F3F;   /* 亮度降到 1/4 */
    }
}

static int utf8_cps(const char *s, int *out, int maxn) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n < maxn) {
        int cp = *p++;
        if (cp >= 0xF0) { cp = (cp & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (cp >= 0xE0) { cp = (cp & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (cp >= 0xC0) { cp = (cp & 31) << 6 | (p[0] & 63); p += 1; }
        out[n++] = cp;
    }
    return n;
}

typedef struct { int cps[48]; int n; uint32_t rgb; } Line;

static void line_utf8(Line *l, const char *s, uint32_t rgb) { l->n = utf8_cps(s, l->cps, 48); l->rgb = rgb; }

/* 来宾内存里的 Big5 名字，可带一个后缀字母（同种敌人区分用） */
static void line_big5(Line *l, const char *prefix, uint32_t name, char suffix, uint32_t rgb) {
    l->n = utf8_cps(prefix, l->cps, 48);
    l->rgb = rgb;
    if (name) {
        size_t len = 0;
        while (len < 32 && g_mem[name + len]) len++;
        l->n += gdi_decode_big5(g_mem + name, (int)len, l->cps + l->n, 48 - l->n - 2);
    }
    if (suffix && l->n < 48) l->cps[l->n++] = suffix;
}

#define EM      14
#define LINE_H  19
#define PAD     6

/* 一块面板：右上角对齐到 (right, top) */
static void panel(Canvas *c, int right, int top, const Line *lines, int n) {
    int wmax = 0;
    for (int i = 0; i < n; i++) { int w = gdi_overlay_width(lines[i].cps, lines[i].n, EM); if (w > wmax) wmax = w; }
    int l = right - wmax - 2 * PAD, b = top + n * LINE_H + 2 * PAD - (LINE_H - EM - 2);
    shade(c, l, top, right, b);
    for (int i = 0; i < n; i++) gdi_overlay_text(c->buf, c->w, c->h, l + PAD, top + PAD + i * LINE_H, lines[i].cps, lines[i].n, EM, lines[i].rgb);
}

/* ---------------------------------------------------------------- 寶物雷達 */
static void draw_radar(Canvas *c, int right, int top) {
    int n = (int)rd(BOX_COUNT);
    if (n < 0 || n > 64) return;
    int left = 0;
    for (int i = 0; i < n; i++) {
        uint32_t id = rd(BOX_LIST + 8u * (uint32_t)i);
        if (id < 1024 && !(rd(BOX_BITS + 4u * (id >> 5)) >> (id & 31) & 1)) left++;
    }
    char s[64];
    Line ln;
    if (n == 0) line_utf8(&ln, "寶箱　本區沒有", 0xB0B0B0);
    else { snprintf(s, sizeof s, "寶箱　剩餘 %d / %d", left, n); line_utf8(&ln, s, left ? 0xFFE08A : 0xB0B0B0); }
    panel(c, right, top, &ln, 1);
}

/* ---------------------------------------------------------------- 戰鬥時序 */
typedef struct {
    int actor;        /* 原版的行动者编号 */
    int enemy;        /* 0 我方 1 敌方 */
    uint32_t flags, name;
    int hp, gauge, speed;
    char suffix;
} Unit;

static int load_units(Unit *u) {
    int n = 0;
    int np = (int)rd(PARTY_N), ne = (int)rd(ENEMY_N);
    if (np < 0 || np > 8 || ne < 0 || ne > 32) return 0;
    for (int i = 0; i < np; i++) {
        uint32_t rec = CHAR_BASE + rd(PARTY_IDS + 4u * (uint32_t)i) * CHAR_SIZE;
        Unit *x = &u[n++];
        x->actor = i; x->enemy = 0; x->suffix = 0;
        x->flags = rd(rec + 0x08); x->name = rd(rec + 0x14);
        x->hp = (int)rd(rec + 0x1C); x->gauge = (int)rd(rec + 0x30); x->speed = (int)rd(rec + 0x70);
    }
    for (int i = 0; i < ne; i++) {
        uint32_t e = ENEMY_BASE + (uint32_t)i * ENEMY_SIZE, type = rd(e + 4);
        Unit *x = &u[n++];
        x->actor = (int)rd(e); x->enemy = 1; x->suffix = 0;
        x->flags = rd(e + 0x08);
        x->name = rd(ETYPE_BASE + type * ETYPE_SIZE + 0x70);
        x->hp = (int)rd(e + 0x14); x->gauge = (int)rd(e + 0x20);
        x->speed = (int)rd(ETYPE_BASE + type * ETYPE_SIZE + 0x28);
    }
    /* 同名的敌人加 A、B、C… 区分 */
    for (int i = 0; i < n; i++) {
        if (!u[i].enemy) continue;
        int same = 0, idx = 0;
        for (int k = 0; k < n; k++) if (u[k].enemy && u[k].name == u[i].name) { if (k < i) idx++; same++; }
        if (same > 1) u[i].suffix = (char)('A' + idx);
    }
    return n;
}

/* 照原版规则往后推 want 个行动者，返回实际推出的个数 */
static int predict(Unit *u, int n, int *out, int want) {
    int got = 0;
    for (int guard = 0; got < want && guard < 4000; guard++) {
        int best = ACT_COST, who = -1;
        for (int i = 0; i < n; i++) {   /* 我方在前、敌方在后，与原版的比较次序一致 */
            if (u[i].flags & BLOCKED) continue;
            if (u[i].gauge >= best) { best = u[i].gauge; who = i; }
        }
        if (who >= 0) { out[got++] = who; u[who].gauge -= ACT_COST; continue; }
        int moved = 0;
        for (int i = 0; i < n; i++) {
            int s = u[i].speed;
            if ((u[i].flags & BLOCKED) || u[i].hp <= 0) { s = 0; if (u[i].enemy) u[i].gauge = 0; }
            if (u[i].flags & SLOWED) s = s * 3 / 4;
            u[i].gauge += s;
            moved |= s > 0;
        }
        if (!moved) break;
    }
    return got;
}

static void draw_order(Canvas *c, int right, int top) {
    Unit u[MAX_UNITS];
    int n = load_units(u);
    if (n <= 0) return;
    Line lines[SHOW_NEXT + 2];
    int nl = 0;
    line_utf8(&lines[nl++], "行動順序", 0xFFE08A);
    int cur = -1;
    if (rd(BTL_STATE) == 2 && rd(BTL_SUB) != 0) {   /* 已选出行动者、正在行动 */
        int a = (int)rd(BTL_ACTOR);
        for (int i = 0; i < n; i++) if (u[i].actor == a) cur = i;
    }
    if (cur >= 0) line_big5(&lines[nl++], "→ ", u[cur].name, u[cur].suffix, u[cur].enemy ? 0xFF9C9C : 0x9CD8FF);
    int next[SHOW_NEXT];
    int k = predict(u, n, next, cur >= 0 ? SHOW_NEXT - 1 : SHOW_NEXT);
    for (int i = 0; i < k; i++) {
        char pre[8];
        snprintf(pre, sizeof pre, "%d ", i + 1);
        const Unit *x = &u[next[i]];
        line_big5(&lines[nl++], pre, x->name, x->suffix, x->enemy ? 0xFF9C9C : 0x9CD8FF);
    }
    if (nl > 1) panel(c, right, top, lines, nl);
}

/* ---------------------------------------------------------------- 入口（ddraw_present 调用） */
void overlay_draw(uint32_t *buf, int w, int h) {
    int mode = (int)rd(MODE);
    if (mode != MODE_FIELD && mode != MODE_BATTLE) return;
    if (mode == MODE_FIELD && !hook_radar_on()) return;
    if (mode == MODE_BATTLE && !hook_order_on()) return;
    Canvas c = { buf, w, h };
    /* 放在游戏视口(0x742308 左/上/右/下)的右上角；宽屏时视口外是黑边 */
    int r = (int)rd(0x742310), t = (int)rd(0x74230C);
    if (r <= 0 || r > w || t < 0 || t >= h) { r = w; t = 0; }
    if (mode == MODE_FIELD) draw_radar(&c, r - 8, t + 8);
    else draw_order(&c, r - 8, t + 64);   /* 顶部一排是我方状态栏，放在它下面 */
}
