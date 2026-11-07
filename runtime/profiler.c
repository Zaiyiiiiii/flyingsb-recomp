/* 采样性能分析（开发用，--profile 开启，仅 Windows）：
 * 后台线程约每毫秒挂起一次主线程，沿宿主调用栈往上找，记下叶子位置和栈上的来宾函数（重编译出的 f_XXXXXXXX）。
 * 重编译代码的宿主栈和来宾调用栈一一对应，所以"栈上出现过的来宾函数"就是它的包含时间。
 * 每 10 秒把统计写到存档目录的 profile.txt（覆盖），程序被直接关掉也有结果。 */
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <dbghelp.h>

#define MAX_DEPTH 48
#define LEAF_SLOTS 4096

typedef struct { uintptr_t fn; uint32_t addr; } HostFn;   /* 按宿主地址排序的来宾函数表 */
static HostFn *g_fns;
static int g_nfns;
static uintptr_t g_gen_lo, g_gen_hi;

static uint32_t *g_incl, *g_self;         /* 按 g_fns 下标：包含 / 来宾自身（含它调用的 API、运行时） */
static uintptr_t g_leaf_pc[LEAF_SLOTS];   /* 叶子宿主地址（按 64 字节归并）的哈希表 */
static uint32_t g_leaf_n[LEAF_SLOTS];
static uint32_t g_total, g_lost;
static HANDLE g_main;
static CRITICAL_SECTION g_cs;
static char g_path[1200];

static int cmp_fn(const void *a, const void *b) {
    uintptr_t x = ((const HostFn *)a)->fn, y = ((const HostFn *)b)->fn;
    return x < y ? -1 : x > y;
}

/* 宿主地址落在哪个来宾函数里；不在重编译代码范围内返回 -1 */
static int fn_index(uintptr_t pc) {
    if (pc < g_gen_lo || pc >= g_gen_hi) return -1;
    int lo = 0, hi = g_nfns - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (g_fns[mid].fn <= pc) lo = mid; else hi = mid - 1;
    }
    return g_fns[lo].fn <= pc ? lo : -1;
}

static void sample(void) {
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_FULL;
    if (SuspendThread(g_main) == (DWORD)-1) return;
    int ok = GetThreadContext(g_main, &ctx);
    uintptr_t pcs[MAX_DEPTH];
    int n = 0;
    if (ok) {
        /* 用 x64 的展开信息走栈（挂起期间完成，之后再统计） */
        CONTEXT c = ctx;
        while (n < MAX_DEPTH && c.Rip) {
            pcs[n++] = (uintptr_t)c.Rip;
            DWORD64 base = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
            if (!rf) {   /* 叶函数：返回地址就在栈顶 */
                c.Rip = *(DWORD64 *)c.Rsp;
                c.Rsp += 8;
            } else {
                void *hd = NULL;
                DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, rf, &c, &hd, &est, NULL);
            }
        }
    }
    ResumeThread(g_main);
    if (!ok || !n) { g_lost++; return; }
    EnterCriticalSection(&g_cs);
    g_total++;
    uintptr_t leaf = pcs[0] & ~(uintptr_t)63;
    uint32_t h = (uint32_t)((leaf >> 6) * 2654435761u) & (LEAF_SLOTS - 1);
    for (int k = 0; k < LEAF_SLOTS; k++, h = (h + 1) & (LEAF_SLOTS - 1)) {
        if (g_leaf_pc[h] == leaf || !g_leaf_pc[h]) { g_leaf_pc[h] = leaf; g_leaf_n[h]++; break; }
    }
    int first = 1;
    int seen[MAX_DEPTH], ns = 0;
    for (int i = 0; i < n; i++) {
        int f = fn_index(pcs[i]);
        if (f < 0) continue;
        if (first) { g_self[f]++; first = 0; }
        int dup = 0;
        for (int k = 0; k < ns; k++) if (seen[k] == f) { dup = 1; break; }
        if (!dup) { seen[ns++] = f; g_incl[f]++; }
    }
    LeaveCriticalSection(&g_cs);
}

typedef struct { uint32_t n; int i; } Row;
static int cmp_row(const void *a, const void *b) { return (int)((const Row *)b)->n - (int)((const Row *)a)->n; }

static void sym_name(uintptr_t pc, char *out, size_t cap) {
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
    memset(buf, 0, sizeof buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), pc, &disp, si)) snprintf(out, cap, "%s+0x%llX", si->Name, (unsigned long long)disp);
    else snprintf(out, cap, "exe+0x%llX", (unsigned long long)(pc - (uintptr_t)GetModuleHandleA(NULL)));
}

static void report(void) {
    EnterCriticalSection(&g_cs);
    FILE *fp = fopen(g_path, "w");
    if (!fp) { LeaveCriticalSection(&g_cs); return; }
    fprintf(fp, "样本 %u（失败 %u），约 1 毫秒一个\n\n", g_total, g_lost);
    Row *rows = (Row *)malloc(sizeof(Row) * (size_t)(g_nfns > LEAF_SLOTS ? g_nfns : LEAF_SLOTS));
    int nr = 0;
    for (int i = 0; i < g_nfns; i++) if (g_incl[i]) { rows[nr].n = g_incl[i]; rows[nr].i = i; nr++; }
    qsort(rows, (size_t)nr, sizeof(Row), cmp_row);
    fprintf(fp, "== 来宾函数 包含时间 ==\n");
    for (int k = 0; k < nr && k < 60; k++)
        fprintf(fp, "%6.2f%%  %08X  (自身 %.2f%%)\n", 100.0 * rows[k].n / (g_total ? g_total : 1), g_fns[rows[k].i].addr,
                100.0 * g_self[rows[k].i] / (g_total ? g_total : 1));
    nr = 0;
    for (int i = 0; i < g_nfns; i++) if (g_self[i]) { rows[nr].n = g_self[i]; rows[nr].i = i; nr++; }
    qsort(rows, (size_t)nr, sizeof(Row), cmp_row);
    fprintf(fp, "\n== 来宾函数 自身时间（含它直接调用的 API 与运行时） ==\n");
    for (int k = 0; k < nr && k < 40; k++)
        fprintf(fp, "%6.2f%%  %08X\n", 100.0 * rows[k].n / (g_total ? g_total : 1), g_fns[rows[k].i].addr);
    nr = 0;
    for (int i = 0; i < LEAF_SLOTS; i++) if (g_leaf_n[i]) { rows[nr].n = g_leaf_n[i]; rows[nr].i = i; nr++; }
    qsort(rows, (size_t)nr, sizeof(Row), cmp_row);
    fprintf(fp, "\n== 叶子位置（宿主） ==\n");
    for (int k = 0; k < nr && k < 40; k++) {
        uintptr_t pc = g_leaf_pc[rows[k].i];
        char nm[300];
        int f = fn_index(pc);
        if (f >= 0) snprintf(nm, sizeof nm, "来宾 %08X", g_fns[f].addr);
        else sym_name(pc, nm, sizeof nm);
        fprintf(fp, "%6.2f%%  %s\n", 100.0 * rows[k].n / (g_total ? g_total : 1), nm);
    }
    free(rows);
    fclose(fp);
    LeaveCriticalSection(&g_cs);
}

static DWORD WINAPI prof_thread(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    DWORD last = GetTickCount();
    for (;;) {
        Sleep(1);
        sample();
        if (GetTickCount() - last >= 10000) { last = GetTickCount(); report(); }
    }
    return 0;
}

void profiler_start(void) {
    g_nfns = g_func_count;
    g_fns = (HostFn *)malloc(sizeof(HostFn) * (size_t)g_nfns);
    for (int i = 0; i < g_nfns; i++) { g_fns[i].fn = (uintptr_t)g_func_table[i].fn; g_fns[i].addr = g_func_table[i].addr; }
    qsort(g_fns, (size_t)g_nfns, sizeof(HostFn), cmp_fn);
    g_gen_lo = g_fns[0].fn;
    g_gen_hi = g_fns[g_nfns - 1].fn + 0x2000;    /* 最后一个函数的长度未知，放宽一些 */
    g_incl = (uint32_t *)calloc((size_t)g_nfns, 4);
    g_self = (uint32_t *)calloc((size_t)g_nfns, 4);
    InitializeCriticalSection(&g_cs);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
    snprintf(g_path, sizeof g_path, "%s/profile.txt", vfs_save_dir());
    atexit(report);
    CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
    host_log("性能采样已开启，结果写到 %s", g_path);
}
#else
void profiler_start(void) { host_log("性能采样只支持 Windows"); }
#endif
