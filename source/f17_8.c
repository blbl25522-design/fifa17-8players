// F17_8: 8 local controllers for FIFA 17 (PC, build 2017-06-09, changelist 3175939).
// Loaded as xinput1_4.dll / xinput1_3.dll / xinput9_1_0.dll from the game folder. Never touches the exe on disk:
//  1. XInput exports backed by Windows.Gaming.Input (pads.c), so user indices 0..7 all work.
//  2. In memory, raises the game's XInput device scan from 4 to 8 slots.
#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "pads.h"

#define F17_PADS 8

static HMODULE g_self;
static char g_ini[MAX_PATH] = "F17_8.ini";   /* F17_8.ini next to the DLL (set in read_config) */
static BYTE *g_base;
static FILE *g_logf;
static CRITICAL_SECTION g_logcs;
static int g_players = 8;
static int g_patch = 1;

void f17_log(const char *fmt, ...) {
    EnterCriticalSection(&g_logcs);
    if (g_logf) {
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(g_logf, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_list a; va_start(a, fmt); vfprintf(g_logf, fmt, a); va_end(a);
        fputc('\n', g_logf); fflush(g_logf);
    }
    LeaveCriticalSection(&g_logcs);
}

// ------------------------------------------------------------------ caller diagnostics
#define MAXC 64
static struct { void *ret; DWORD mask; char fn; } g_calls[MAXC];
static LONG g_ncalls;
static void note(char fn, void *ret, DWORD idx) {
    DWORD m = idx < 31 ? (1u << idx) : 0x80000000u;
    for (LONG i = 0; i < g_ncalls; i++)
        if (g_calls[i].ret == ret && g_calls[i].fn == fn) {
            if (!(g_calls[i].mask & m)) {
                g_calls[i].mask |= m;
                f17_log("%c exe+%llx idx %lu", fn, (unsigned long long)((BYTE *)ret - g_base), idx);
            }
            return;
        }
    EnterCriticalSection(&g_logcs);
    if (g_ncalls < MAXC) {
        g_calls[g_ncalls].ret = ret; g_calls[g_ncalls].fn = fn; g_calls[g_ncalls].mask = m; g_ncalls++;
        LeaveCriticalSection(&g_logcs);
        f17_log("%c new caller exe+%llx idx %lu", fn, (unsigned long long)((BYTE *)ret - g_base), idx);
        return;
    }
    LeaveCriticalSection(&g_logcs);
}

// ------------------------------------------------------------------ patching
typedef struct { DWORD rva; const char *orig; int off; BYTE newv; const char *what; } Patch;
static const Patch g_patches[] = {
    {0x7991767, "418D5604", 3, 8, "XInput hot-plug scan: device table size 4"},
    {0x7991E9D, "83F8040F82", 2, 8, "XInput hot-plug scan: loop bound 4"},
    {0x7990E85, "4183FF040F82", 3, 8, "XInput startup scan: loop bound 4"},
};

static int bytes_eq(const BYTE *p, const char *hex) {
    for (; *hex; hex += 2, p++) {
        unsigned v; sscanf(hex, "%2x", &v);
        if (*p != (BYTE)v) return 0;
    }
    return 1;
}

static int write_mem(void *dst, const void *src, SIZE_T n) {
    DWORD old;
    if (!VirtualProtect(dst, n, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(dst, src, n);
    VirtualProtect(dst, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), dst, n);
    return 1;
}

static int readable(const void *p) {
    MEMORY_BASIC_INFORMATION mb;
    return VirtualQuery(p, &mb, sizeof mb) && mb.State == MEM_COMMIT && !(mb.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

// ------------------------------------------------------------------ inline hooks
static void *alloc_near(BYTE *target) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    ULONG_PTR gran = si.dwAllocationGranularity;
    for (ULONG_PTR off = 0x1000000; off < 0x7FF00000; off += gran * 16) {
        BYTE *cand[2] = {target - off, target + off};
        for (int k = 0; k < 2; k++) {
            ULONG_PTR a = (ULONG_PTR)cand[k] & ~(gran - 1);
            void *p = VirtualAlloc((void *)a, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) {
                LONGLONG d = (BYTE *)p - target;
                if (d > -0x7FF00000LL && d < 0x7FF00000LL) return p;
                VirtualFree(p, 0, MEM_RELEASE);
            }
        }
    }
    return 0;
}

// Detours `site` (whose first `len` bytes are whole, position-independent instructions) to `fn`;
// returns a trampoline that runs the original.
static void *hook(BYTE *site, int len, void *fn) {
    BYTE *t = alloc_near(site);
    if (!t) return 0;
    memcpy(t, site, len);
    BYTE *j = t + len;
    j[0] = 0xFF; j[1] = 0x25; *(DWORD *)(j + 2) = 0; *(void **)(j + 6) = site + len;
    BYTE stub[14] = {0xFF, 0x25, 0, 0, 0, 0};
    *(void **)(stub + 6) = fn;
    BYTE patch[32];
    memcpy(patch, stub, 14);
    for (int i = 14; i < len; i++) patch[i] = 0x90;
    if (!write_mem(site, patch, len)) return 0;
    return t;
}

// EA pad device server (XInput+DInput "controller cache", 4 entries of 0x148 at +0x98)
#define RVA_PADSERVER_CTOR 0x702BD90
typedef void *(*CtorFn)(void *self, void *a2, void *a3, void *a4);
static CtorFn g_origCtor;
static void *g_servers[8];
static LONG g_nservers;

// server->Notify(entry, connected): calls callback [server+8](entry, connected, [server+0x10])
#define RVA_PADSERVER_NOTIFY 0x702C870
typedef void (*NotifyFn)(void *self, void *entry, unsigned char conn);
static NotifyFn g_origNotify;
static void hooked_notify(void *self, void *entry, unsigned char conn) {
    BYTE *s = (BYTE *)self, *cb = *(BYTE **)(s + 8);
    static LONG nn;
    if (InterlockedIncrement(&nn) <= 64)
        f17_log("notify server=%p entry=+0x%llx idx=%llu type=%lu user=%lu conn=%u cb=exe+%llx ctx=%p", self,
                (unsigned long long)((BYTE *)entry - s), *(unsigned long long *)((BYTE *)entry + 0x10),
                *(DWORD *)((BYTE *)entry + 0x104), *(DWORD *)((BYTE *)entry + 0x108), conn,
                (unsigned long long)(cb - g_base), *(void **)(s + 0x10));
    g_origNotify(self, entry, conn);
    if (nn <= 64) f17_log("notify done");
}

static void log_stack(const char *tag) {
    void *bt[16]; USHORT nb = RtlCaptureStackBackTrace(1, 16, bt, NULL);
    char line[600]; int k = 0;
    for (USHORT j = 0; j < nb && k < 560; j++) {
        BYTE *b = (BYTE *)bt[j];
        if (b >= g_base && b < g_base + 0x11359000) k += sprintf(line + k, " exe+%llx", (unsigned long long)(b - g_base));
        else k += sprintf(line + k, " %p", b);
    }
    f17_log("%s stack:%s", tag, line);
}

// ---- exit diagnostics: who ends the process?
typedef LONG (NTAPI *NtTermFn)(HANDLE, LONG);
static NtTermFn g_ntTerm;
static void log_exit(const char *what, UINT code) {
    f17_log("%s code=%08x tid %lu", what, code, GetCurrentThreadId());
    void *bt[24]; USHORT nb = RtlCaptureStackBackTrace(1, 24, bt, NULL);
    char line[800]; int k = 0;
    for (USHORT q = 0; q < nb && k < 760; q++) {
        BYTE *b = (BYTE *)bt[q];
        if (b >= g_base && b < g_base + 0x20000000) k += sprintf(line + k, " exe+%llx", (unsigned long long)(b - g_base));
        else k += sprintf(line + k, " %p", b);
    }
    f17_log("   exit stack:%s", line);
}
static BOOL WINAPI my_IsProcessorFeaturePresent(DWORD f) {
    if (f == 23) { log_exit("IsProcessorFeaturePresent(FASTFAIL) -> FALSE", 23); return FALSE; }
    return f < 64 ? *(volatile BYTE *)(0x7FFE0274 + f) : FALSE;
}
static BOOL WINAPI my_TerminateProcess(HANDLE h, UINT code) {
    if (h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId()) log_exit("TerminateProcess(self)", code);
    return g_ntTerm(h, (LONG)code) >= 0;
}
static void WINAPI my_ExitProcess(UINT code) { log_exit("ExitProcess", code); g_ntTerm(GetCurrentProcess(), (LONG)code); }
static void patch_api(const char *dll, const char *name, void *fn) {
    BYTE *p = (BYTE *)GetProcAddress(GetModuleHandleA(dll), name);
    if (!p) { f17_log("api %s!%s not found", dll, name); return; }
    BYTE stub[14] = {0xFF, 0x25, 0, 0, 0, 0}; *(void **)(stub + 6) = fn;
    f17_log("api hook %s!%s %s", dll, name, write_mem(p, stub, 14) ? "ok" : "FAILED");
}
static void install_exit_diag(void) {
    g_ntTerm = (NtTermFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtTerminateProcess");
    patch_api("kernelbase.dll", "IsProcessorFeaturePresent", my_IsProcessorFeaturePresent);
    patch_api("kernel32.dll", "IsProcessorFeaturePresent", my_IsProcessorFeaturePresent);
    patch_api("kernelbase.dll", "TerminateProcess", my_TerminateProcess);
    patch_api("kernel32.dll", "TerminateProcess", my_TerminateProcess);
    patch_api("kernel32.dll", "ExitProcess", my_ExitProcess);
}

#include "padserver_patches.h"
/* CM vtable slot hooks: 10 = SetSide(id, side), 14 = GetSide(id) */
typedef void (*SetSideFn)(BYTE *self, int id, int side);
typedef int (*GetSideFn)(BYTE *self, int id);
static SetSideFn g_origSetSide; static GetSideFn g_origGetSide;
static volatile LONG g_nSet, g_nGet; static volatile DWORD g_lastSet, g_lastGet;
static void ov_apply_side(int id, int *side);
static void hooked_setside(BYTE *self, int id, int side) {
    InterlockedIncrement(&g_nSet); g_lastSet = GetTickCount();
    ov_apply_side(id, &side);
    g_origSetSide(self, id, side);
}
static int hooked_getside(BYTE *self, int id) {
    InterlockedIncrement(&g_nGet); g_lastGet = GetTickCount();
    return g_origGetSide(self, id);
}
static void install_side_hooks(void) {
    void **vt = (void **)(g_base + 0x39BDC98);
    if (vt[10] != (void *)(g_base + 0x73FB810)) { f17_log("side hooks: vtable unexpected"); return; }
    g_origSetSide = (SetSideFn)vt[10]; g_origGetSide = (GetSideFn)vt[14];
    void *a = (void *)hooked_setside, *b = (void *)hooked_getside;
    int ok = write_mem(&vt[10], &a, 8) && write_mem(&vt[14], &b, 8);
    f17_log("side hooks %s (get=exe+%llx)", ok ? "ok" : "FAILED", (unsigned long long)((BYTE *)g_origGetSide - g_base));
}
static DWORD WINAPI side_stats_thread(LPVOID p) {
    (void)p;
    for (;;) { Sleep(1000); LONG s1 = InterlockedExchange(&g_nSet, 0), g1 = InterlockedExchange(&g_nGet, 0); if (s1 || g1) f17_log("side calls/s: set %ld get %ld", s1, g1); }
}
static void set_watch(void *addr);
static BYTE *volatile g_guardArm, *g_guardLo, *g_guardHi, *volatile g_guardPage; static volatile LONG g_reprot;
static void *g_watch;
static DWORD WINAPI watch_thread(LPVOID p) { (void)p; set_watch(g_watch); return 0; }
static int g_psActive;   // 1 when the pad server was widened to 8 entries

// Verify every pad-server patch site, then apply all of them (all-or-nothing).
static int apply_padserver_patches(void) {
    int n = sizeof g_ps / sizeof g_ps[0];
    for (int i = 0; i < n; i++) {
        BYTE *p = g_base + g_ps[i].rva;
        if (!readable(p) || memcmp(p, g_ps[i].orig, g_ps[i].len) != 0) {
            f17_log("pad server site exe+%lx does not match; 8-pad server NOT enabled", g_ps[i].rva);
            return 0;
        }
    }
    for (int i = 0; i < n; i++) {
        BYTE *p = g_base + g_ps[i].rva + g_ps[i].off;
        DWORD v = g_ps[i].newv;
        if (!write_mem(p, &v, g_ps[i].size)) { f17_log("ERROR writing pad server patch exe+%lx", g_ps[i].rva); return 0; }
    }
    f17_log("pad server widened to 8 entries (%d patches, object size 0x%X)", n, PS_NEW_SIZE);
    return 1;
}

static void *hooked_ctor(void *self, void *a2, void *a3, void *a4) {
    f17_log("pad server ctor this=%p ret=exe+%llx", self, (unsigned long long)((BYTE *)__builtin_return_address(0) - g_base));
    if (g_psActive && GetPrivateProfileIntA("F17_8", "Debug", 0, g_ini)) {
        g_guardArm = (BYTE *)self;   // page-protect trap armed after the ctor
    }
    void *r = g_origCtor(self, a2, a3, a4);
    LONG n = InterlockedIncrement(&g_nservers) - 1;
    if (n < 8) g_servers[n] = self;
    if (g_psActive) {
        BYTE *s = (BYTE *)self;
        for (int i = 0; i < 8; i++) {   // relocated per-pad records {id, 0, -1, 0}
            unsigned long long *rec = (unsigned long long *)(s + PS_NEW_RECORDS + i * 0x20);
            rec[0] = (unsigned long long)i; rec[1] = 0; rec[2] = ~0ULL; rec[3] = 0;
        }
        for (int i = 0; i < 8; i++) ((DWORD *)(s + PS_NEW_PKT))[i] = 0;   // relocated packet-number array
        for (int i = 4; i < 8; i++) {   // entries 4..7: owner back-pointer and index (Init does 0..3)
            BYTE *e = s + PS_NEW_ENTRIES + i * 0x148;
            *(void **)(e + 8) = self;
            *(unsigned long long *)(e + 0x10) = (unsigned long long)i;
        }
        f17_log("pad server %p: entries at +0x%X, records at +0x%X ready; [+0x648]=%llx", self, PS_NEW_ENTRIES,
                PS_NEW_RECORDS, *(unsigned long long *)(s + 0x648));
    }
    if (g_guardArm == (BYTE *)self) {
        g_guardLo = (BYTE *)self + 0x5B8; g_guardHi = (BYTE *)self + 0x6E0;   // mouse + keyboard sub-objects
        g_guardPage = (BYTE *)((ULONG_PTR)((BYTE *)self + 0x648) & ~0xFFFULL);
        DWORD op; VirtualProtect(g_guardPage, 0x1000, PAGE_READONLY, &op);
        f17_log("guard: page %p read-only, watching %p..%p", g_guardPage, g_guardLo, g_guardHi);
    }
    return r;
}

// Probe: the game-level controller system (global at exe+4B1C010), used by SideSelect's GetNumControllers.
static void dump_obj(const char *name, BYTE *o, SIZE_T n) {
    char path[MAX_PATH]; sprintf(path, "D:/F17_8/work/%s.bin", name);
    if (!readable(o) || !readable(o + n - 1)) { f17_log("probe %s %p not readable", name, o); return; }
    FILE *f = fopen(path, "wb"); if (f) { fwrite(&o, 8, 1, f); fwrite(o, 1, n, f); fclose(f); }
}
static DWORD WINAPI probe_thread(LPVOID p) {
    (void)p;
    for (int round = 0; round < 6; round++) {
        Sleep(30000);
        BYTE *cs = *(BYTE **)(g_base + 0x4B1C010);
        if (!cs || !readable(cs)) { f17_log("probe: controller system not ready"); continue; }
        BYTE **vt = *(BYTE ***)cs;
        int (*getNum)(void *) = (int (*)(void *))vt[1];
        f17_log("probe: ctrlsys=%p vt=exe+%llx v1=exe+%llx GetNumControllers=%d", cs, (unsigned long long)((BYTE *)vt - g_base),
                (unsigned long long)((BYTE *)getNum - g_base), getNum(cs));
        char nm[32]; sprintf(nm, "ctrlsys_%d", round); dump_obj(nm, cs, 0x2000);
        {
            void *a = ((void *(*)(void))(g_base + 0x6D3FC70))();
            void *o = 0; ((void **(*)(void **, void *))(g_base + 0x6D5F4F0))(&o, a);
            if (o) {
                BYTE **ov = *(BYTE ***)o;
                int c6 = ((int (*)(void *, int, int))ov[0xa8 / 8])(o, 6, 2);
                int c1 = ((int (*)(void *, int, int))ov[0xa8 / 8])(o, 1, 0);
                char cl[64]; int k2 = 0;
                for (int i = 0; i < 10; i++) k2 += sprintf(cl + k2, "%d", ((unsigned char (*)(void *, int))ov[0x40 / 8])(o, i) & 1);
                f17_log("probe: ctrlmgr src=%p obj=%p vt=exe+%llx cnt(6,2)=%d cnt(1,0)=%d connected[0..9]=%s m40=exe+%llx ma8=exe+%llx", a, o,
                        (unsigned long long)((BYTE *)ov - g_base), c6, c1, cl, (unsigned long long)(ov[8] - g_base), (unsigned long long)(ov[21] - g_base));
                sprintf(nm, "ctrlmgr_%d", round); dump_obj(nm, (BYTE *)o, 0x1000);
                ((void (*)(void *))ov[1])(o);
            }
        }
        if (round == 0) {   /* per-controller settings service (used at match start, vt[0x58] get / vt[0x68] create) */
            void *a = ((void *(*)(void))(g_base + 0x6D3FC70))();
            void *o = 0; ((void **(*)(void **, void *))(g_base + 0x6D5F670))(&o, a);
            if (o) {
                BYTE **ov = *(BYTE ***)o;
                char line[400]; int k2 = 0;
                for (int i = 0; i < 20; i++) k2 += sprintf(line + k2, " %llx", (unsigned long long)(ov[i] - g_base));
                f17_log("probe: settings svc obj=%p vt=exe+%llx slots:%s", o, (unsigned long long)((BYTE *)ov - g_base), line);
            }
        }
        for (int k = 0; k < g_nservers && k < 8; k++) {
            BYTE *sv = (BYTE *)g_servers[k];
            f17_log("probe: server%d %p cb30=exe+%llx ctx38=%p cb08=exe+%llx ctx10=%p f40=%p", k, sv,
                    (unsigned long long)(*(BYTE **)(sv + 0x30) - g_base), *(void **)(sv + 0x38),
                    (unsigned long long)(*(BYTE **)(sv + 0x08) - g_base), *(void **)(sv + 0x10), *(void **)(sv + 0x40));
            void *ctx = *(void **)(sv + 0x38);
            if (ctx) { sprintf(nm, "cbctx_%d", round); dump_obj(nm, (BYTE *)ctx, 0x1000);
                f17_log("probe: ctx vt=exe+%llx", (unsigned long long)(*(BYTE **)ctx - g_base)); }
        }
        BYTE *ss = *(BYTE **)(g_base + 0x4B1CBB8);
        if (ss && readable(ss)) { sprintf(nm, "sideadp_%d", round); dump_obj(nm, ss, 0x1000);
            f17_log("probe: sideselect obj=%p vt=exe+%llx", ss, (unsigned long long)(*(BYTE **)ss - g_base)); }
    }
    return 0;
}

// Controller system GetNumControllers (vtable slot 1 of exe+3b2a3e0): game-level controller count (4 pads + keyboard).
#define RVA_GETNUMCTRL 0x7CB2B20
typedef int (*GetNumFn)(void *);
static GetNumFn g_origGetNum; static int g_numCtrl;
static int hooked_getnum(void *self) {
    int r = g_origGetNum(self);
    static LONG n; if (InterlockedIncrement(&n) <= 5) f17_log("GetNumControllers -> %d (override %d)", r, g_numCtrl);
    return g_numCtrl > 0 ? g_numCtrl : r;
}

// Controller manager (vtable exe+39bdc98) connect/disconnect: log who reports which controller id.
typedef void (*CmIdFn)(void *self, int id);
static CmIdFn g_origCmConn, g_origCmDisc;
static void log_caller(const char *what, void *self, int id, void *ret) {
    static LONG n; if (InterlockedIncrement(&n) > 60) return;
    void *bt[8]; USHORT nb = RtlCaptureStackBackTrace(2, 8, bt, NULL);
    char line[300]; int k = 0;
    for (USHORT q = 0; q < nb && k < 260; q++) { BYTE *b = (BYTE *)bt[q]; if (b >= g_base && b < g_base + 0x20000000) k += sprintf(line + k, " %llx", (unsigned long long)(b - g_base)); }
    f17_log("%s(%d) mgr=%p from exe+%llx |%s", what, id, self, (unsigned long long)((BYTE *)ret - g_base), line);
}
static void hooked_cm_conn(void *self, int id) { log_caller("ctrl CONNECT", self, id, __builtin_return_address(0)); g_origCmConn(self, id); }
static int g_cm8;
static void hooked_cm_disc(void *self, int id) {
    /* stage 8.3: the FE layer only tracks ids 0..6, so at match start/restart it drops id 7 and the game reopens
       Side Select. Keep id 7 while the 8th pad is really connected. */
    if (id == 7 && g_cm8) { HJPadState p; if (hj_pad_get(7, &p) && p.connected) { static LONG n; if (InterlockedIncrement(&n) <= 20) f17_log("ctrl DISCONNECT(7) ignored (8th pad connected)"); return; } }
    log_caller("ctrl DISCONNECT", self, id, __builtin_return_address(0)); g_origCmDisc(self, id);
}

// FE controller state SetConnected(this, id, connected) at exe+7a45280 — logs ids coming from the input layer.
typedef void (*SetConnFn)(void *self, int id, unsigned char conn);
static SetConnFn g_origSetConn;
static void hooked_setconn(void *self, int id, unsigned char conn) {
    static int last[16]; static LONG n;
    if (id >= 0 && id < 16 && last[id] != conn + 1 && InterlockedIncrement(&n) < 80) {
        last[id] = conn + 1;
        void *bt[8]; USHORT nb = RtlCaptureStackBackTrace(1, 8, bt, NULL); char line[300]; int k = 0;
        for (USHORT q = 0; q < nb && k < 260; q++) { BYTE *b = (BYTE *)bt[q]; if (b >= g_base && b < g_base + 0x20000000) k += sprintf(line + k, " %llx", (unsigned long long)(b - g_base)); }
        f17_log("FE SetConnected(id=%d, %u) this=%p |%s", id, conn, self, line);
    }
    g_origSetConn(self, id, conn);
}

// FE input-device message handler exe+7e1a7e0(?, ?, ?, msg): msg->{idx, type}; id = idx + 7*type, dropped if >= 5.
typedef void (*DevMsgFn)(void *a, void *b, void *c, int *msg);
static DevMsgFn g_origDevMsg;
static void hooked_devmsg(void *a, void *b, void *c, int *msg) {
    static unsigned seen[8]; static LONG n;
    int idx = msg[0], type = msg[1];
    if (idx >= 0 && idx < 32 && type >= 0 && type < 8 && !(seen[type] & (1u << idx)) && InterlockedIncrement(&n) < 60) {
        seen[type] |= 1u << idx;
        f17_log("FE device msg: idx=%d type=%d -> id %d%s", idx, type, idx + 7 * type, idx + 7 * type >= 8 ? " (over cap)" : "");
    }
    g_origDevMsg(a, b, c, msg);
}

// FEInputHandler dispatcher vtable slot 6 (exe+3b57418 -> exe+7e1ab20): per-device input state; log callers.
typedef void (*DevStateFn)(void *self, int *desc, void *s1, void *s2);
static DevStateFn g_origDevState;
static void hooked_devstate(void *self, int *desc, void *s1, void *s2) {
    static unsigned seen[8]; static LONG n;
    int idx = desc[0], type = desc[1];
    if (idx >= 0 && idx < 32 && type >= 0 && type < 8 && !(seen[type] & (1u << idx)) && InterlockedIncrement(&n) < 40) {
        seen[type] |= 1u << idx;
        void *bt[10]; USHORT nb = RtlCaptureStackBackTrace(1, 10, bt, NULL); char line[300]; int k = 0;
        for (USHORT q = 0; q < nb && k < 260; q++) { BYTE *b = (BYTE *)bt[q]; if (b >= g_base && b < g_base + 0x20000000) k += sprintf(line + k, " %llx", (unsigned long long)(b - g_base)); }
        f17_log("FE device state: idx=%d type=%d |%s", idx, type, line);
    }
    g_origDevState(self, desc, s1, s2);
}

// Input manager ctor (exe+7360b80) builds 7 device entries (0x20 each: kind, idx, devIdx(q), idx, -1(q)):
// idx 0..3 pads, 4 keyboard, 5 mouse(kind 4), 6 kind 3. ExtraPads=N turns slots 5..(4+N) into pads 4..(3+N).
typedef void (*SortFn)(BYTE *b, BYTE *e, long long n, unsigned char f);
static SortFn g_sortOrig; static int g_extraPads;
static void ov_kbd_is_pad(void); static int kbd_pad_live(void); static volatile int g_kbdPad; static int g_input8;
static void pre_sort(BYTE *b, BYTE *e, long long n, unsigned char f) {
    int cnt = (int)((e - b) / 0x20);
    for (int i = 0; i < cnt && i < 8; i++)
        f17_log("input dev list[%d]: kind=%d idx=%d dev=%lld x=%d", i, *(int *)(b + i * 0x20), *(int *)(b + i * 0x20 + 4),
                *(long long *)(b + i * 0x20 + 8), *(int *)(b + i * 0x20 + 0x10));
    if (g_kbdPad < 0) g_kbdPad = kbd_pad_live();
    if (g_kbdPad == 1 && cnt > 4) {
        BYTE *r = b + 4 * 0x20;
        *(int *)r = 0; *(int *)(r + 4) = 4; *(long long *)(r + 8) = 4; *(int *)(r + 0x10) = 4; *(long long *)(r + 0x14) = -1;
        BYTE *q = g_base + 0x73EBFC0 + 8; BYTE nop2[2] = {0x90, 0x90};   // pad settings: id 4 -> slot 0 (was null = keyboard)
        int okSet = q[0] == 0x74 && q[1] == 0x11 && write_mem(q, nop2, 2);
        ov_kbd_is_pad();
        f17_log("input dev list[4] -> pad device 4 = 7th pad (keyboard slot), settings %s", okSet ? "ok" : "NOT patched");
    }
    for (int k = 0; k < g_extraPads; k++) {
        int slot = 5 + k; if (slot >= cnt) break;
        BYTE *r = b + slot * 0x20; HJPadState st; int conn = hj_pad_get(4 + k, &st) && st.connected;
        *(int *)r = conn ? 0 : 1; *(int *)(r + 4) = slot; *(long long *)(r + 8) = 4 + k;
        *(int *)(r + 0x10) = slot; *(long long *)(r + 0x14) = -1;
        f17_log("input dev list[%d] -> pad device %d (connected %d)", slot, 4 + k, conn);
    }
    if (g_input8 && cnt > 7) {   /* stage 8.1: 8th entry (added by the input8 cave) = pad device 7 = 8th pad */
        BYTE *r = b + 7 * 0x20; HJPadState st; int conn = hj_pad_get(7, &st) && st.connected;
        *(int *)r = conn ? 0 : 1; *(int *)(r + 4) = 7; *(long long *)(r + 8) = 7;
        *(int *)(r + 0x10) = 7; *(long long *)(r + 0x14) = -1;
        f17_log("input dev list[7] -> pad device 7 = 8th pad (connected %d)", conn);
    }
    g_sortOrig(b, e, n, f);
}
static void install_input_list_patch(void) {
    BYTE *site = g_base + 0x7360D2C;
    if (!g_extraPads) return;
    if (!bytes_eq(site, "E84FF6FFFF")) { f17_log("input list patch: unexpected bytes"); return; }
    BYTE *stub = alloc_near(site); if (!stub) { f17_log("input list patch: no stub"); return; }
    stub[0] = 0xFF; stub[1] = 0x25; *(DWORD *)(stub + 2) = 0; *(void **)(stub + 6) = (void *)pre_sort;
    g_sortOrig = (SortFn)(g_base + 0x7360380);
    BYTE call[5] = {0xE8}; *(int *)(call + 1) = (int)(stub - (site + 5));
    f17_log("input list patch (ExtraPads=%d) %s", g_extraPads, write_mem(site, call, 5) ? "ok" : "FAILED");
}

// FE controller state object (vt exe+3ad6c18, ctor exe+7a407b0, 0x9e8 bytes): its inline per-id arrays already
// hold 7 ids (bytes +0x18 stride 0x47, dwords +0x20c), but the per-id table and the id caps stop at 5.
static const struct { DWORD rva; const char *orig, *repl, *what; } g_fePatches[] = {
    {0x7A407F3, "458DBFF65D0018", "458DBFF85D0018", "FECS ctor count 5->7 (r15)"},
    {0x7A4080C, "458D4FFC", "458D4FFA", "FECS alloc flags kept (r15-6)"},
    {0x7A4081C, "8D928101703C", "8D922104703C", "FECS table alloc 0x690->0x930"},
    {0x7A4082F, "8D6B04", "8D6B06", "FECS table init 5->7"},
    {0x7A446E4, "83F805", "83F807", "FECS input cap 5->7"},
    {0x7A44821, "83F805", "83F807", "FECS state cap 5->7"},
    {0x7A44BFA, "83FA05", "83FA07", "FECS scan loop 5->7"},
    {0x7E1A7F0, "83F805", "83F807", "FE device msg cap 5->7"},
};
// More FECS per-id getters capped at 5 (id 6 = 6th pad was ignored in menus). Applied one by one.
static const struct { DWORD rva; const char *orig, *repl, *what; } g_fePatches2[] = {
    {0x7A413A9, "83FB05", "83FB07", "FECS id cap 5->7 @7a413a9"},
    {0x7A42054, "83FA05", "83FA07", "FECS id cap 5->7 @7a42054"},
    {0x7A42084, "83FA05", "83FA07", "FECS id cap 5->7 @7a42084"},
    {0x7A42564, "83FA05", "83FA07", "FECS id cap 5->7 @7a42564"},
    {0x7A43874, "83FA05", "83FA07", "FECS id cap 5->7 @7a43874"},
    {0x7A44124, "83FA05", "83FA07", "FECS id cap 5->7 @7a44124"},
    {0x7A44192, "83FB05", "83FB07", "FECS id cap 5->7 @7a44192"},
    {0x7A44260, "83FB05", "83FB07", "FECS id cap 5->7 @7a44260"},
};
// exe+7ada100(this, id) refreshes one controller's settings-derived state; when it differs it calls
// exe+7ad9f60(team obj, newState, id), which crashed (null list) after in-match side changes. Ids 5/6 share the
// pad settings of ids 1/2 (cm patch "pad settings for ids 5,6"), so their state can flip. Skip that call for 5/6.
typedef void (*StateChgFn)(void *o, unsigned st, int id);
static void hooked_statechg(void *o, unsigned st, int id) {
    static LONG n; if (InterlockedIncrement(&n) <= 40) f17_log("ctrl state change id=%d -> %u%s", id, st & 0xff, id >= 5 ? " (skipped)" : "");
    if (id >= 5) return;
    // 7ad9f60 fetches a service (6d3fc70 -> 73d9490) and walks the list from its vt[0x98](0, 0) without a null
    // check; after in-match side changes that list can be missing (crash at 7ad9fed). Check it first.
    void *a = ((void *(*)(void))(g_base + 0x6D3FC70))();
    void *svc = 0; ((void **(*)(void **, void *))(g_base + 0x73D9490))(&svc, a);
    if (!svc) { f17_log("ctrl state change id=%d skipped (no service)", id); return; }
    void *lst = ((void *(*)(void *, int, int))(*(BYTE ***)svc)[0x98 / 8])(svc, 0, 0);
    if (!lst) { f17_log("ctrl state change id=%d skipped (no list)", id); return; }
    ((StateChgFn)(g_base + 0x7AD9F60))(o, st, id);
}
static void install_statechg_guard(void) {
    BYTE *site = g_base + 0x7ADA164;
    if (site[0] != 0xE8 || site + 5 + *(int *)(site + 1) != g_base + 0x7AD9F60) { f17_log("state guard: unexpected bytes"); return; }
    BYTE *stub = alloc_near(site); if (!stub) { f17_log("state guard: no stub"); return; }
    stub[0] = 0xFF; stub[1] = 0x25; *(DWORD *)(stub + 2) = 0; *(void **)(stub + 6) = (void *)hooked_statechg;
    BYTE call[5] = {0xE8}; *(int *)(call + 1) = (int)(stub - (site + 5));
    f17_log("state guard %s", write_mem(site, call, 5) ? "ok" : "FAILED");
}

// Stage 8.5 (ini FE8, needs Input8): FECS id 7 for the 8th pad (P8 Start/pause, FE input). The dword array
// (+0x20c, stride 0x11c, disp32 at every site) moves to a new tail +0x9e8 (8*0x11c -> object 0x12c8); the byte
// array (+0x18, stride 0x47, disp8) then grows in place over the freed dwords (8*0x47 -> ends +0x250 < +0x9d0).
// Only the ctor (7a407b0) and the input update (7a447xx) touch these arrays (scan of 7a40000-7a46000).
static int g_fe8;
static const struct { DWORD rva; const char *orig, *repl, *what; } g_fe8Patches[] = {
    {0x7A422FF, "BAE8090000", "BAC8120000", "FECS alloc 0x9e8->0x12c8"},
    {0x7A4087E, "488D8F0C020000", "488D8FE8090000", "FECS ctor dwords +0x20c->+0x9e8"},
    {0x7A447AF, "FF84870C020000", "FF8487E8090000", "FECS input dwords inc"},
    {0x7A447B8, "4489A4870C020000", "4489A487E8090000", "FECS input dwords store"},
    {0x7A447C4, "83BC870C02000014", "83BC87E809000014", "FECS input dwords cmp"},
};
static void fe8_repl(DWORD rva, BYTE *b, int len) {
    if (rva == 0x7A407F3 && b[3] == 0xF8) b[3] = 0xF9;                 /* r15 count 7 -> 8 */
    else if (rva == 0x7A4080C && b[3] == 0xFA) b[3] = 0xF9;            /* alloc flags r15-7 = 1 */
    else if (rva == 0x7A4081C && b[2] == 0x21 && b[3] == 0x04) { b[2] = 0x71; b[3] = 0x05; }   /* table 0x930 -> 0xa80 */
    else if (rva == 0x7A4082F && b[2] == 6) b[2] = 7;                  /* table init 7 -> 8 */
    else if (len == 3 && b[0] == 0x83 && b[2] == 7) b[2] = 8;           /* id caps 7 -> 8 */
}
// v8.6: the FE input update (exe+7a44690, void (fecs, who{idx,kind}, state, prev)) numbers a device kind*7+idx.
// The 8th pad is kind 0 idx 7 = 7, but the keyboard (kind 1 idx 0) is ALSO 7: with the cap at 8 its key states
// reached P8's slot as phantom held Right/Start (v8.5 test). Drop non-pad devices that land on id >= 7.
typedef void (*FeInFn)(void *fe, int *who, void *st, void *prev);
static FeInFn g_origFeIn;
static void hooked_fe_input(void *fe, int *who, void *st, void *prev) {
    int id = who[1] * 7 + who[0];
    if (id >= 5) { static int seen[16]; int k = (who[1] & 3) * 4 + (who[0] & 3);
        if (!seen[k]) { seen[k] = 1; f17_log("FE input: device idx=%d kind=%d -> id %d%s", who[0], who[1], id, (who[1] && id >= 7) ? " (dropped: not a pad)" : ""); } }
    if (who[1] != 0 && id >= 7) return;
    if (who[1] == 0 && (id == 0 || id == 7) && st) {   /* v8.7 diagnostic: log FE button-state changes of P1 and P8 */
        static BYTE last[8][0x64]; static LONG nlog;
        if (memcmp(last[id], st, 0x64) && InterlockedIncrement(&nlog) <= 400) {
            memcpy(last[id], st, 0x64); char line[600]; int k = 0;
            for (int b = 0; b < 0x64 && k < 560; b++) if (((BYTE *)st)[b]) k += sprintf(line + k, " %d:%02x", b, ((BYTE *)st)[b]);
            HJPadState hp; int okp = hj_pad_get(id == 0 ? 0 : 7, &hp);
            f17_log("FEST id%d pad[%04x lt%d rt%d lx%d ly%d]%s |%s", id, okp ? hp.buttons : 0xffff, okp ? hp.lt : 0, okp ? hp.rt : 0, okp ? hp.lx : 0, okp ? hp.ly : 0, "", k ? line : " (all zero)");
        }
    }
    static int p8idle = -1; if (p8idle < 0) p8idle = GetPrivateProfileIntA("F17_8", "P8Idle", 1, g_ini);
    if (id == 7 && who[1] == 0 && st && p8idle) {
        /* v8.7: P8 menu state shows phantom held Right/Start. While the real 8th pad is idle, hand the FE a
           neutral button block (bytes 0..0x46) instead. */
        HJPadState hp;
        if (hj_pad_get(7, &hp) && !hp.buttons && hp.lt < 30 && hp.rt < 30 && abs(hp.lx) < 8000 && abs(hp.ly) < 8000 && abs(hp.rx) < 8000 && abs(hp.ry) < 8000) {
            BYTE tmp[0x64]; memcpy(tmp, st, 0x64); memset(tmp, 0, 0x47);
            g_origFeIn(fe, who, tmp, prev); return;
        }
    }
    g_origFeIn(fe, who, st, prev);
}
static int apply_fe_patches(void) {
    int n = sizeof g_fePatches / sizeof g_fePatches[0];
    if (g_fe8) {   /* all-or-nothing: the object size and every array site move together, before any FECS exists */
        int m = sizeof g_fe8Patches / sizeof g_fe8Patches[0], okb = 1;
        for (int i = 0; i < m; i++) if (!bytes_eq(g_base + g_fe8Patches[i].rva, g_fe8Patches[i].orig)) { okb = 0; f17_log("FE8: unexpected bytes at exe+%lx (%s)", g_fe8Patches[i].rva, g_fe8Patches[i].what); }
        if (!okb) g_fe8 = 0;
        else for (int i = 0; i < m; i++) {
            BYTE buf[16]; int len = (int)strlen(g_fe8Patches[i].repl) / 2;
            for (int k = 0; k < len; k++) { unsigned v; sscanf(g_fe8Patches[i].repl + 2 * k, "%2x", &v); buf[k] = (BYTE)v; }
            f17_log("FE8: %s %s", g_fe8Patches[i].what, write_mem(g_base + g_fe8Patches[i].rva, buf, len) ? "ok" : "FAILED");
        }
    }
    for (int i = 0; i < n; i++)
        if (!bytes_eq(g_base + g_fePatches[i].rva, g_fePatches[i].orig)) {
            f17_log("FE7: unexpected bytes at exe+%lx (%s); not applied", g_fePatches[i].rva, g_fePatches[i].what);
            return 0;
        }
    for (int i = 0; i < n; i++) {
        BYTE buf[16]; int len = (int)strlen(g_fePatches[i].repl) / 2;
        for (int k = 0; k < len; k++) { unsigned v; sscanf(g_fePatches[i].repl + 2 * k, "%2x", &v); buf[k] = (BYTE)v; }
        if (g_fe8) fe8_repl(g_fePatches[i].rva, buf, len);
        f17_log(g_fe8 ? "FE8: %s %s" : "FE7: %s %s", g_fePatches[i].what, write_mem(g_base + g_fePatches[i].rva, buf, len) ? "ok" : "FAILED");
    }
    int ok2 = 0, n2 = sizeof g_fePatches2 / sizeof g_fePatches2[0];
    for (int i = 0; i < n2; i++) {
        BYTE *q = g_base + g_fePatches2[i].rva;
        if (!bytes_eq(q, g_fePatches2[i].orig)) { f17_log("FE7: %s skipped (bytes %02x %02x %02x)", g_fePatches2[i].what, q[0], q[1], q[2]); continue; }
        BYTE buf[3] = {q[0], q[1], (BYTE)(g_fe8 ? 8 : 7)};
        if (write_mem(q, buf, 3)) ok2++;
    }
    if (g_fe8) { BYTE *fi = g_base + 0x7A44690;
        if (bytes_eq(fi, "4889E0555657415441554156415748")) g_origFeIn = (FeInFn)hook(fi, 14, hooked_fe_input);
        f17_log("FE8: keyboard/pad id 7 guard %s", g_origFeIn ? "ok" : "FAILED (unexpected bytes)"); }
    f17_log("FE%d: extra id caps 5->%d: %d/%d", g_fe8 ? 8 : 7, g_fe8 ? 8 : 7, ok2, n2);
    return 1;
}

// Controller manager (vt exe+39bdc98): 0x20-byte player records at +0x30 (idx, type, dev, flag, -1, r, g, b),
// count at +0xd0 -> moved to +0x110 so records 5 and 6 fit (object 0xd8 -> 0x118). Records 5/6 = pads dev 5/6.
#include "cm_patches.h"
typedef void *(*CmCtorFn)(BYTE *self, void *a);
typedef void (*CmBuildFn)(BYTE *self);
static CmCtorFn g_origCmCtor; static CmBuildFn g_origCmBuild; static int g_cmActive; static BYTE *volatile g_cmObj;
/* stage 8.2: with Input8 the CM holds 8 records (+0x30..+0x130), count at +0x130, object 0x138 */
static int g_cmCntOff = 0x110, g_cmMax = 7;
static void *hooked_cm_ctor(BYTE *self, void *a) {
    void *r = g_origCmCtor(self, a);
    memset(self + 0xD0, 0xFF, g_cmCntOff - 0xD0); *(int *)(self + g_cmCntOff) = 0; g_cmObj = self;
    f17_log("ctrl mgr constructed at %p (%d-record layout)", self, g_cmMax);
    return r;
}
static void hooked_cm_build(BYTE *self) {
    g_origCmBuild(self);
    int *cnt = (int *)(self + g_cmCntOff);
    static const BYTE col[2][3] = {{0x00, 0xC8, 0xFF}, {0xFF, 0x8C, 0x00}};
    for (int k = 0; k < g_extraPads && k < 2 && *cnt >= 5 + k && *cnt < 7; k++) {
        int i = *cnt; int *rec = (int *)(self + 0x30 + i * 0x20);
        rec[0] = i; rec[1] = 0; rec[2] = 5 + k; rec[3] = 0; rec[4] = -1;
        rec[5] = col[k][0]; rec[6] = col[k][1]; rec[7] = col[k][2];
        (*cnt)++;
    }
    if (g_cm8 && *cnt == 7) {   /* stage 8.2: record 7 = input slot 7 = 8th pad (P8) */
        int *rec = (int *)(self + 0x30 + 7 * 0x20);
        rec[0] = 7; rec[1] = 0; rec[2] = 7; rec[3] = 0; rec[4] = -1; rec[5] = 0xFF; rec[6] = 0x50; rec[7] = 0xB4;
        (*cnt)++;
    }
    if (g_kbdPad == 1 && *cnt > 4) {
        int *r4 = (int *)(self + 0x30 + 4 * 0x20);
        f17_log("ctrl mgr record 4 was (%d,%d,%d,%d) -> pad", r4[0], r4[1], r4[2], r4[3]);
        r4[1] = 0; r4[2] = 4; r4[5] = 0xB4; r4[6] = 0x50; r4[7] = 0xFF;
    }
    f17_log("ctrl mgr build: %d records", *cnt);
}
/* stage 8.2: turn a CM7 replacement into its 8-record form (count +0x110 -> +0x130, caps 7 -> 8, alloc 0x138) */
static void cm8_repl(const char *what, BYTE *b, int len) {
    if (!strncmp(what, "count+0x110", 11)) { for (int k = 0; k + 3 < len; k++) if (b[k] == 0x10 && b[k + 1] == 0x01 && !b[k + 2] && !b[k + 3]) { b[k] = 0x30; break; } }
    else if (!strncmp(what, "cap 5->7", 8) || !strncmp(what, "loop 5->7", 9) || !strncmp(what, "id scan 5->7", 12)) { if (b[len - 1] == 7) b[len - 1] = 8; }
    else if (!strncmp(what, "clamp 7", 7)) { if (b[2] == 7 && b[12] == 6) { b[2] = 8; b[12] = 7; } }
    else if (!strncmp(what, "pad settings", 12)) { if (b[0xC] == 6) b[0xC] = 7; }   /* id 7 -> pad settings slot 3 */
    else if (!strncmp(what, "CM alloc", 8)) { if (b[2] == 0x09 && b[3] == 0x5F) b[2] = 0x29; }   /* 0x118 -> 0x138 */
}
static int apply_cm_patches(void) {
    int n = sizeof g_cmPatches / sizeof g_cmPatches[0];
    BYTE *ctor = g_base + 0x73DC4D0, *build = g_base + 0x73F5E10;
    for (int i = 0; i < n; i++)
        if (!bytes_eq(g_base + g_cmPatches[i].rva, g_cmPatches[i].orig)) {
            f17_log("CM7: unexpected bytes at exe+%lx (%s); not applied", g_cmPatches[i].rva, g_cmPatches[i].what);
            return 0;
        }
    if (!bytes_eq(ctor, "48894C24085357") || !bytes_eq(build, "48895C240848897C2410554889E54883EC40")) {
        f17_log("CM7: ctor/builder bytes unexpected; not applied"); return 0;
    }
    int bad = 0;
    for (int i = n - 1; i >= 0; i--) {   /* alloc size first, so no object is ever smaller than the new layout */
        BYTE buf[32]; int len = (int)strlen(g_cmPatches[i].repl) / 2;
        for (int k = 0; k < len; k++) { unsigned v; sscanf(g_cmPatches[i].repl + 2 * k, "%2x", &v); buf[k] = (BYTE)v; }
        if (g_cm8) cm8_repl(g_cmPatches[i].what, buf, len);
        if (!write_mem(g_base + g_cmPatches[i].rva, buf, len)) { bad++; f17_log("CM7: FAILED %s", g_cmPatches[i].what); }
    }
    g_origCmCtor = (CmCtorFn)hook(ctor, 20, hooked_cm_ctor);
    g_origCmBuild = (CmBuildFn)hook(build, 18, hooked_cm_build);
    if (g_cm8) {   /* stage 8.3: in-match indicator palette (CM vt[18] exe+73eaad0, RGBA as R<<24|G<<16|B<<8|A):
                      ids 4..7 get the side-panel colours of P7, P5, P6, P8 (was cyan, purple, brown, orange); v8.4: P5 light blue */
        static const DWORD rva[4] = {0x73EAB0E, 0x73EAB16, 0x73EAB1E, 0x73EAB26};
        static const DWORD was[4] = {0x00C8C8FF, 0xAE00F7FF, 0xA05A00FF, 0xFF9900FF}, now[4] = {0xB450FFFF, 0x00C8FFFF, 0xFF8C00FF, 0xFF50B4FF};
        int okc = 0;
        for (int k = 0; k < 4; k++) { BYTE *p = g_base + rva[k]; if (p[0] == 0xC7 && p[1] == 0x44 && p[2] == 0x24 && *(DWORD *)(p + 4) == was[k] && write_mem(p + 4, &now[k], 4)) okc++; }
        f17_log("CM8: in-match colours ids 4-7 -> panel colours (%d/4)", okc);
    }
    f17_log("CM%d: %d patches applied, %d failed; ctor hook %s, builder hook %s", g_cmMax, n - bad, bad,
            g_origCmCtor ? "ok" : "FAILED", g_origCmBuild ? "ok" : "FAILED");
    return !bad && g_origCmCtor && g_origCmBuild;
}


// Side Select limits. The game-mode GetSideSelectSettings (exe+7cab060) hands the FE three values:
// MAX_CONTROLLERS_HOME / _AWAY / _TOTAL_ALLOWED_IN_GAME = 4 ("A maximum of four controllers may be selected at once").
// Raise the three immediates (mov r8d,4) to 7 so 7 pads can be on the sides together. Retries for late-unpacked code.
static const DWORD g_sideCapRva[3] = {0x7CAB160, 0x7CAB176, 0x7CAB18C};
static const char *g_sideCapWhat[3] = {"MAX_CONTROLLERS_HOME", "MAX_CONTROLLERS_AWAY", "MAX_CONTROLLERS_TOTAL_ALLOWED_IN_GAME"};
static int side_cap_try(int cap) {
    for (int i = 0; i < 3; i++) {
        BYTE *p = g_base + g_sideCapRva[i];
        if (p[0] != 0x41 || p[1] != 0xB8 || p[3] || p[4] || p[5] || (p[2] != 4 && p[2] != (BYTE)cap)) return 0;
    }
    int ok = 0;
    for (int i = 0; i < 3; i++) {
        BYTE v = (BYTE)cap;
        if (write_mem(g_base + g_sideCapRva[i] + 2, &v, 1)) ok++;
        else f17_log("side cap: FAILED %s", g_sideCapWhat[i]);
    }
    f17_log("side cap: %s / AWAY / TOTAL 4 -> %d (%d/3 ok)", g_sideCapWhat[0], cap, ok);
    return ok == 3;
}
static DWORD WINAPI side_cap_thread(LPVOID a) {
    int cap = (int)(INT_PTR)a;
    for (int t = 0; t < 600; t++) { if (side_cap_try(cap)) return 0; Sleep(100); }
    f17_log("side cap: unexpected bytes at exe+7cab160; limit stays 4");
    return 0;
}

// Restart-match crash (user 2026-12-22, EXCEPTION at exe+80aa8b5): exe+7b06930 loops over all controllers
// (GetNumControllers = 7 now) and calls the per-user match stats reset exe+7b06350(this, id). The stats object keeps
// only 5 per-user lists ([obj + id*8 + 0x5268]); id 5/6 read past them (null -> crash). Skip ids >= 5 there.
typedef void (*StatsResetFn)(void *self, int id);
static StatsResetFn g_origStatsReset;
static volatile LONG g_statsSkips;
static void hooked_stats_reset(void *self, int id) {
    if (id >= 5) { if (InterlockedIncrement(&g_statsSkips) <= 20) f17_log("stats reset: skipped id %d (5-user table)", id); return; }
    g_origStatsReset(self, id);
}
static void install_stats_guard(void) {
    BYTE *p = g_base + 0x7B06350;
    if (bytes_eq(p, "4889E0554154415541564157488DA868FEFFFF") || bytes_eq(p, "488BC4554154415541564157488DA868FEFFFF"))
        g_origStatsReset = (StatsResetFn)hook(p, 19, hooked_stats_reset);
    f17_log("stats reset guard %s", g_origStatsReset ? "ok" : "FAILED (unexpected bytes)");
}

// Controller-settings crash (user 2026-12-23, EXCEPTION at exe+55b8b67): FE message handler exe+55b8b30 indexes
// [obj+0x30]+0x128 by the controller slot in the message (+4) through an identity table; the settings screen sent
// slot -1 (no controller) -> table[-1] = garbage -> bad pointer. Ignore messages with a negative slot.
typedef unsigned long long (*FeSlotMsgFn)(void *self, void *a2, void *a3, BYTE *msg);
static FeSlotMsgFn g_origFeSlotMsg;
static volatile LONG g_feSlotSkips;
static unsigned long long hooked_fe_slot_msg(void *self, void *a2, void *a3, BYTE *msg) {
    if (msg && *(int *)(msg + 4) < 0) {
        if (InterlockedIncrement(&g_feSlotSkips) <= 20) f17_log("ctrl settings msg: skipped slot %d", *(int *)(msg + 4));
        return 1;
    }
    return g_origFeSlotMsg(self, a2, a3, msg);
}
static void install_fe_slot_guard(void) {
    BYTE *p = g_base + 0x55B8B30;
    if (bytes_eq(p, "48895C2408574883EC20488B5930")) g_origFeSlotMsg = (FeSlotMsgFn)hook(p, 14, hooked_fe_slot_msg);
    f17_log("ctrl settings guard %s", g_origFeSlotMsg ? "ok" : "FAILED (unexpected bytes)");
}
#include "input8.c"
#include "overlay.c"

// ---- Dev tool (ini Extract=1): dump every Scaleform movie (GFX/CFX/FWS/CWS) from the game's own cas archives,
// decompressing blocks with the game's built-in zstd v0.6 decoder (exe+77107f0). Output: D:/F17_8/work/gfx/.
typedef size_t (*ZstdFn)(void *dst, size_t cap, const void *src, size_t n);
static ZstdFn g_zstd;
static int g_nExtract;
static int blk_ok(const BYTE *h, const BYTE *end) {
    if (end - h < 8 || (h[5] >> 4) != 7 || (h[4] != 0 && h[4] != 0x0F)) return 0;
    DWORD ds = (h[0] << 24) | (h[1] << 16) | (h[2] << 8) | h[3], cs = ((h[5] & 0xF) << 16) | (h[6] << 8) | h[7];
    if (ds == 0 || ds > 0x100000) return 0;
    if (h[4] == 0x0F && (end - h < 12 || *(DWORD *)(h + 8) != 0xFD2FB526)) return 0;
    return (DWORD)(end - h - 8) >= (h[4] == 0 ? ds : cs);
}
static void extract_cas(const char *path, int casId) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    HANDLE mp = CreateFileMappingA(f, 0, PAGE_READONLY, 0, 0, 0);
    const BYTE *base = mp ? (const BYTE *)MapViewOfFile(mp, FILE_MAP_READ, 0, 0, 0) : 0;
    if (!base) { if (mp) CloseHandle(mp); CloseHandle(f); return; }
    const BYTE *p = base, *end = base + sz.QuadPart;
    static BYTE dst[0x110000];
    FILE *out = 0; unsigned long long want = 0, got = 0; int nblk = 0, nres = 0, zerr = 0;
    while (p + 8 <= end) {
        if (!blk_ok(p, end)) {   /* resync: data not wrapped in blocks */
            if (out) { fclose(out); out = 0; }
            nres++; p++;
            while (p + 8 <= end && !blk_ok(p, end)) p++;
            continue;
        }
        DWORD ds = (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3], cs = ((p[5] & 0xF) << 16) | (p[6] << 8) | p[7];
        int type = p[4]; DWORD n = type == 0 ? ds : cs;
        const BYTE *src = p + 8; unsigned long long blockPos = p - base; p += 8 + n; nblk++;
        const BYTE *data; size_t len;
        if (type == 0) { data = src; len = n; }
        else {
            len = g_zstd(dst, sizeof dst, src, n);
            if (zerr < 4 && len != ds) { zerr++; f17_log("extract: zstd at %llx ds=%lx -> %llx", blockPos, ds, (unsigned long long)len); }
            if (len > sizeof dst) continue; data = dst;
        }
        if (out) {
            fwrite(data, 1, len, out); got += len;
            if (got >= want) { fclose(out); out = 0; }
            continue;
        }
        /* ring of recent blocks; on a keyword hit dump 96 blocks before and 96 after */
        static BYTE *ring[96]; static size_t rlen[96]; static int rpos, rcnt;
        if (!ring[0]) for (int k = 0; k < 96; k++) ring[k] = (BYTE *)malloc(0x110000);
        memcpy(ring[rpos], data, len); rlen[rpos] = len; rpos = (rpos + 1) % 96; if (rcnt < 96) rcnt++;
        int hit = 0;
        static char key[64]; static size_t klen;
        if (!klen) { GetPrivateProfileStringA("F17_8", "ExtractKey", "updateBAGLabels", key, sizeof key, g_ini); klen = strlen(key); }
        for (size_t q = 0; q + klen <= len && !hit; q++)
            if (data[q] == key[0] && !memcmp(data + q, key, klen)) hit = 1;
            else if (q + 4 <= len && (data[q] == 'C' || data[q] == 'Z') && (data[q + 1] == 'W' || data[q + 1] == 'F') && (data[q + 2] == 'S' || data[q + 2] == 'X') && data[q + 3] >= 6 && data[q + 3] <= 0x20 && q + 10 <= len && data[q + 8] == 0x78) hit = 3;
        if (hit) {
            char fn[MAX_PATH]; sprintf(fn, "D:/F17_8/work/gfx/c%02d_%010llx_hit%d.bin", casId, blockPos, hit);
            out = fopen(fn, "wb");
            if (out) {
                for (int k = 0; k < rcnt; k++) { int ix = (rpos - rcnt + k + 96) % 96; fwrite(ring[ix], 1, rlen[ix], out); }
                want = 96 * 0x10000ull; got = 0; g_nExtract++;
                f17_log("extract: keyword %d hit in c%02d block %llx", hit, casId, blockPos);
            }
            rcnt = 0;
        }
    }
    if (out) fclose(out);
    UnmapViewOfFile(base); CloseHandle(mp); CloseHandle(f);
    f17_log("extract: c%02d done (%d blocks, %d resyncs, %d movies so far)", casId, nblk, nres, g_nExtract);
}
static int g_casId;
static void extract_dir(const char *dir) {
    char pat[MAX_PATH]; sprintf(pat, "%s/*", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.') continue;
        char p[MAX_PATH]; sprintf(p, "%s/%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) extract_dir(p);
        else { size_t l = strlen(fd.cFileName); if (l > 4 && !_stricmp(fd.cFileName + l - 4, ".cas")) { f17_log("extract: c%02d = %s", g_casId, p); extract_cas(p, g_casId++); } }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static DWORD WINAPI extract_thread(LPVOID p) {
    (void)p;
    BYTE *fn = g_base + 0x77107F0;
    for (int t = 0; t < 600 && !(readable(fn) && bytes_eq(fn, "B8D8540200E8")); t++) Sleep(100);
    if (!bytes_eq(fn, "B8D8540200E8")) { f17_log("extract: zstd decoder not found"); return 0; }
    g_zstd = (ZstdFn)fn;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    Sleep(20000);
    CreateDirectoryA("D:/F17_8/work/gfx", 0);
    f17_log("extract: start");
    extract_dir("D:/Games/FIFA 17/Update/Patch/Data/Win32/superbundlelayout");
    extract_dir("D:/Games/FIFA 17/Data/Win32/superbundlelayout");
    f17_log("extract: finished, %d movies", g_nExtract);
    return 0;
}

static void set_watch(void *addr);
static DWORD WINAPI watch_trigger_thread(LPVOID p) {   /* dev: bridge/watch.txt "<record>" arms DR0 on that record's side */
    (void)p;
    for (;;) {
        Sleep(500);
        FILE *f = fopen("D:/F17_8/bridge/watch.txt", "r"); if (!f) continue;
        int rec = -1; fscanf(f, "%d", &rec); fclose(f); DeleteFileA("D:/F17_8/bridge/watch.txt");
        if (rec >= 0 && rec < g_cmMax && g_cmObj) set_watch(g_cmObj + 0x40 + rec * 0x20);
    }
}
static DWORD WINAPI late_hooks_thread(LPVOID p) {
    (void)p;
    for (int t = 0; t < 24000 && !g_origSetConn; t++) {
        if (readable(g_base + 0x7A45280) && (bytes_eq(g_base + 0x7A45280, "498BDC5556415441554157") || bytes_eq(g_base + 0x7A45280, "4989E35556415441554157"))) {
            g_origSetConn = (SetConnFn)hook(g_base + 0x7A45280, 15, hooked_setconn);
            f17_log("FE SetConnected hook %s after %d ms", g_origSetConn ? "ok" : "FAILED", t * 5);
        } else Sleep(5);
    }
    {
        void **slot = (void **)(g_base + 0x3B57418);
        if (*slot == (void *)(g_base + 0x7E1AB20)) {
            void *fn = (void *)hooked_devstate; g_origDevState = (DevStateFn)*slot;
            f17_log("FE device state vtable hook %s", write_mem(slot, &fn, 8) ? "ok" : "FAILED");
        } else f17_log("FE device state slot unexpected");
    }
    for (int t = 0; t < 24000 && !g_origDevMsg; t++) {
        if (readable(g_base + 0x7E1A7E0) && bytes_eq(g_base + 0x7E1A7E0, "534883EC20416B4104074C89CB410301")) {
            g_origDevMsg = (DevMsgFn)hook(g_base + 0x7E1A7E0, 16, hooked_devmsg);
            f17_log("FE device msg hook %s", g_origDevMsg ? "ok" : "FAILED");
        } else Sleep(5);
    }
    if (!g_origSetConn) { BYTE *q = g_base + 0x7A45280; f17_log("FE SetConnected hook: bytes never matched: %02x %02x %02x %02x %02x %02x", q[0], q[1], q[2], q[3], q[4], q[5]); }
    return 0;
}


// Guard: device-object "remove" message handler (exe+63ee650, msg 0x48a1840f) indexes an 8-slot table with
// msg+0x28 unchecked; an object that never got a slot arrives with index -1 and crashed the game at startup.
// Out-of-range index -> skip to the function's own exit (unlock + return).
static volatile LONG g_badIdx;
static void install_slot_guard(void) {
    BYTE *site = g_base + 0x63EE6AB;
    if (!bytes_eq(site, "8B6D284C8D34EF498B76404885F67450")) { f17_log("slot guard: unexpected bytes"); return; }
    BYTE *s = VirtualAlloc(0, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE), *p = s;
    if (!s) return;
    static const BYTE a[] = {0x8B, 0x6D, 0x28, 0x83, 0xFD, 0x08, 0x73, 0x19, 0x4C, 0x8D, 0x34, 0xEF, 0x49, 0x8B, 0x76, 0x40, 0x48, 0x85, 0xF6};
    memcpy(p, a, sizeof a); p += sizeof a;
    p[0] = 0xFF; p[1] = 0x25; *(DWORD *)(p + 2) = 0; *(void **)(p + 6) = site + 14; p += 14;     // -> je at 63ee6b9
    *p++ = 0x48; *p++ = 0xB8; *(void **)p = (void *)&g_badIdx; p += 8;
    *p++ = 0xF0; *p++ = 0xFF; *p++ = 0x00;                                                        // lock inc [rax]
    p[0] = 0xFF; p[1] = 0x25; *(DWORD *)(p + 2) = 0; *(void **)(p + 6) = g_base + 0x63EE7F8;      // unlock + return
    BYTE j[14] = {0xFF, 0x25, 0, 0, 0, 0}; *(void **)(j + 6) = s;
    f17_log("slot guard %s", write_mem(site, j, 14) ? "ok" : "FAILED");
}

static DWORD WINAPI init_thread(LPVOID unused) {
    (void)unused;
    if (!g_patch || g_players <= 4) { f17_log("patching disabled (Patch=%d MaxPlayers=%d)", g_patch, g_players); return 0; }
    // The exe unpacks its code at startup: wait until every patch site shows the expected bytes.
    int n = sizeof g_patches / sizeof g_patches[0], ok = 0;
    for (int t = 0; t < 12000 && !ok; t++) {
        ok = 1;
        for (int i = 0; i < n; i++) {
            BYTE *p = g_base + g_patches[i].rva;
            if (!readable(p) || !bytes_eq(p, g_patches[i].orig)) { ok = 0; break; }
        }
        if (!ok) Sleep(1);
    }
    if (!ok) {
        for (int i = 0; i < n; i++) {
            BYTE *p = g_base + g_patches[i].rva;
            f17_log("site %s at exe+%lx: %02x %02x %02x %02x", g_patches[i].what, g_patches[i].rva,
                    readable(p) ? p[0] : 0, readable(p) ? p[1] : 0, readable(p) ? p[2] : 0, readable(p) ? p[3] : 0);
        }
        f17_log("ERROR: game code not recognised (other FIFA 17 build?). Running as plain 4-pad XInput.");
        return 0;
    }
    for (int i = 0; i < n; i++) {
        BYTE v = (BYTE)g_players;
        BYTE *p = g_base + g_patches[i].rva + g_patches[i].off;
        if (write_mem(p, &v, 1)) f17_log("patched %s -> %d", g_patches[i].what, v);
        else f17_log("ERROR: could not patch %s", g_patches[i].what);
    }
    install_slot_guard();
    install_statechg_guard();
    BYTE *ctor = g_base + RVA_PADSERVER_CTOR;
    if (bytes_eq(ctor, "48894C2408574883EC4048C7442430FEFFFFFF")) {
        // Hook first, then widen: the ctor hook must exist before any server is built with the new layout.
        g_origCtor = (CtorFn)hook(ctor, 19, hooked_ctor);
        f17_log("pad server ctor hook %s", g_origCtor ? "installed" : "FAILED");
        BYTE *nt = g_base + RVA_PADSERVER_NOTIFY;
        if (bytes_eq(nt, "574883EC3048C7442420FEFFFFFF")) g_origNotify = (NotifyFn)hook(nt, 14, hooked_notify);
        f17_log("pad server notify hook %s", g_origNotify ? "installed" : "FAILED");
        g_extraPads = GetPrivateProfileIntA("F17_8", "ExtraPads", 0, g_ini);
        install_input_list_patch();
        install_input8();
        g_fe8 = g_input8 && GetPrivateProfileIntA("F17_8", "FE8", 0, g_ini);
        if (GetPrivateProfileIntA("F17_8", "FE7", g_extraPads ? 1 : 0, g_ini) && apply_fe_patches())
        {
            if (g_input8 && GetPrivateProfileIntA("F17_8", "CM8", 1, g_ini)) { g_cm8 = 1; g_cmCntOff = 0x130; g_cmMax = 8; }
            g_cmActive = GetPrivateProfileIntA("F17_8", "CM7", 1, g_ini) ? apply_cm_patches() : 0;
        }
        if (g_cmActive) { install_stats_guard(); install_fe_slot_guard(); int cap = GetPrivateProfileIntA("F17_8", "SideCap", g_cmMax, g_ini); if (cap > 4 && cap <= g_cmMax) CloseHandle(CreateThread(0, 0, side_cap_thread, (LPVOID)(INT_PTR)cap, 0, 0)); install_side_hooks(); overlay_start(); if (GetPrivateProfileIntA("F17_8", "SideStats", 0, g_ini)) CloseHandle(CreateThread(0, 0, side_stats_thread, 0, 0, 0)); }
        if (bytes_eq(g_base + 0x73E2FA0, "574883EC3048C7442420FEFFFFFF")) g_origCmConn = (CmIdFn)hook(g_base + 0x73E2FA0, 14, hooked_cm_conn);
        if (bytes_eq(g_base + 0x73E8370, "574883EC3048C7442420FEFFFFFF")) g_origCmDisc = (CmIdFn)hook(g_base + 0x73E8370, 14, hooked_cm_disc);
        f17_log("ctrl mgr hooks: connect %s, disconnect %s", g_origCmConn ? "ok" : "FAILED", g_origCmDisc ? "ok" : "FAILED");
        CloseHandle(CreateThread(0, 0, late_hooks_thread, 0, 0, 0));
        if (GetPrivateProfileIntA("F17_8", "WatchTrigger", 0, g_ini)) CloseHandle(CreateThread(0, 0, watch_trigger_thread, 0, 0, 0));
        if (GetPrivateProfileIntA("F17_8", "Extract", 0, g_ini))
            CloseHandle(CreateThread(0, 4 << 20, extract_thread, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0));
        g_numCtrl = GetPrivateProfileIntA("F17_8", "NumControllers", 0, g_ini);
        if (g_numCtrl && bytes_eq(g_base + RVA_GETNUMCTRL, "574883EC3048C7442420FEFFFFFF"))
            g_origGetNum = (GetNumFn)hook(g_base + RVA_GETNUMCTRL, 14, hooked_getnum);
        if (g_numCtrl) f17_log("GetNumControllers hook %s", g_origGetNum ? "installed" : "FAILED");
        if (GetPrivateProfileIntA("F17_8", "ExitDiag", 0, g_ini)) install_exit_diag();
        if (!GetPrivateProfileIntA("F17_8", "PadServer", 1, g_ini)) f17_log("pad server widening disabled (PadServer=0)");
        else if (g_origCtor && g_nservers == 0) g_psActive = apply_padserver_patches();
        else if (g_nservers) f17_log("pad server already built before patching; 8-pad server NOT enabled");
    } else f17_log("pad server ctor: unexpected bytes");
    return 0;
}

// ------------------------------------------------------------------ XInput exports
typedef struct { DWORD dwPacketNumber; WORD wButtons; BYTE bLT, bRT; SHORT LX, LY, RX, RY; } XSTATE;
typedef struct { WORD l, r; } XVIB;
typedef struct { BYTE Type, SubType; WORD Flags; WORD wButtons; BYTE bLT, bRT; SHORT LX, LY, RX, RY; XVIB Vibration; } XCAPS;

#define RET() __builtin_return_address(0)

// Input slot N of the game reads pad-server device N (its idx), not the devIdx field: slots 5/6 read devices 5/6.
// So with ExtraPads the game's XInput users are 0-3 -> pads 0-3, 4 -> pad 4 (unused copy, keyboard slot),
// 5 -> pad 4, 6 -> pad 5: the server lists 7 users and slot 5/6 get the 5th/6th pad.
// KeyboardPad: with a 7th pad connected at start, the keyboard's input slot (4) becomes that pad (P7).
// XInput user 4 is the device slot 4 reads: the 7th pad then, else a copy of pad 4 (keeps users 5/6 on entries 5/6).
static int g_kbdPadCfg = 1; static volatile int g_kbdPad = -1;   // -1 undecided, 0 keyboard, 1 pad
static int kbd_pad_live(void) { HJPadState p; return g_kbdPadCfg && g_extraPads >= 2 && hj_pad_get(6, &p); }
static int xmap(DWORD i) {
    if (!g_extraPads) return (int)i;
    if (i == 4) return (g_kbdPad == 1 || (g_kbdPad < 0 && kbd_pad_live())) ? 6 : 4;
    if (i == 7 && g_input8) return 7;   /* stage 8.1: XInput user 7 = 8th pad */
    return i >= 5 ? (int)i - 1 : (int)i;
}

static DWORD get_state(DWORD i, XSTATE *s) {
    if (!s || i >= (DWORD)g_players) return ERROR_DEVICE_NOT_CONNECTED;
    static volatile LONG waited;
    if (!waited) {   /* first query made once the pad thread runs: let it list the pads first */
        DWORD t = GetTickCount(); int ok = hj_pads_wait_ready(4000);
        if (ok >= 0 && !InterlockedExchange(&waited, 1))
            f17_log("XInput query waited %lu ms for pads (%s)", GetTickCount() - t, ok ? "listed" : "none found");
    }
    HJPadState p;
    if (!hj_pad_get(xmap(i), &p)) return ERROR_DEVICE_NOT_CONNECTED;
    s->dwPacketNumber = p.packet;
    memcpy(&s->wButtons, &p.buttons, 12);
    return ERROR_SUCCESS;
}

__declspec(dllexport) DWORD WINAPI XInputGetState(DWORD i, XSTATE *s) { note('G', RET(), i); return get_state(i, s); }
DWORD WINAPI XInputGetStateEx(DWORD i, XSTATE *s) { note('E', RET(), i); return get_state(i, s); }

__declspec(dllexport) DWORD WINAPI XInputSetState(DWORD i, XVIB *v) {
    if (!v || i >= (DWORD)g_players) return ERROR_DEVICE_NOT_CONNECTED;
    HJPadState p;
    if (!hj_pad_get(xmap(i), &p)) return ERROR_DEVICE_NOT_CONNECTED;
    hj_pad_rumble(xmap(i), v->l, v->r);
    return ERROR_SUCCESS;
}

__declspec(dllexport) DWORD WINAPI XInputGetCapabilities(DWORD i, DWORD flags, XCAPS *c) {
    (void)flags;
    note('C', RET(), i);
    if (!c || i >= (DWORD)g_players) return ERROR_DEVICE_NOT_CONNECTED;
    HJPadState p;
    if (!hj_pad_get(xmap(i), &p)) return ERROR_DEVICE_NOT_CONNECTED;
    memset(c, 0, sizeof *c);
    c->Type = 1; c->SubType = 1; c->wButtons = 0xF3FF; c->bLT = c->bRT = 255;
    c->LX = c->LY = c->RX = c->RY = (SHORT)0xFFC0; c->Vibration.l = c->Vibration.r = 0xFFFF;
    return ERROR_SUCCESS;
}

__declspec(dllexport) void WINAPI XInputEnable(BOOL e) { (void)e; }

__declspec(dllexport) DWORD WINAPI XInputGetDSoundAudioDeviceGuids(DWORD i, GUID *a, GUID *b) {
    (void)i; if (a) memset(a, 0, sizeof *a); if (b) memset(b, 0, sizeof *b);
    return ERROR_DEVICE_NOT_CONNECTED;
}

__declspec(dllexport) DWORD WINAPI XInputGetAudioDeviceIds(DWORD i, LPWSTR a, UINT *b, LPWSTR c, UINT *d) {
    (void)i; (void)a; (void)b; (void)c; (void)d;
    return ERROR_DEVICE_NOT_CONNECTED;
}

__declspec(dllexport) DWORD WINAPI XInputGetBatteryInformation(DWORD i, BYTE type, BYTE *info) {
    (void)type;
    HJPadState p;
    if (!info || i >= (DWORD)g_players) return ERROR_DEVICE_NOT_CONNECTED;
    if (!hj_pad_get(xmap(i), &p)) return ERROR_DEVICE_NOT_CONNECTED;
    info[0] = 1; info[1] = 3;
    return ERROR_SUCCESS;
}

__declspec(dllexport) DWORD WINAPI XInputGetKeystroke(DWORD i, DWORD r, void *k) {
    (void)i; (void)r; (void)k;
    return ERROR_EMPTY;
}

// ------------------------------------------------------------------ init
static void read_config(void) {
    char path[MAX_PATH];
    GetModuleFileNameA(g_self, path, MAX_PATH);
    char *s = strrchr(path, '\\');
    if (s) strcpy(s + 1, "F17_8.ini");
    strcpy(g_ini, path);
    int p = GetPrivateProfileIntA("F17_8", "MaxPlayers", 8, path);
    g_players = p < 4 ? 4 : p > F17_PADS ? F17_PADS : p;
    g_extraPads = GetPrivateProfileIntA("F17_8", "ExtraPads", 0, path);
    g_kbdPadCfg = GetPrivateProfileIntA("F17_8", "KeyboardPad", 1, path);
    g_patch = GetPrivateProfileIntA("F17_8", "Patch", 1, path);
    char v[16];
    GetPrivateProfileStringA("F17_8", "VirtualPads", "auto", v, sizeof v, path);
    int mode = (_stricmp(v, "on") == 0 || strcmp(v, "1") == 0) ? 1 : (_stricmp(v, "off") == 0 || strcmp(v, "0") == 0) ? 2 : 0;
    hj_pads_config(mode, 0);
}

static LONG g_inited;

#include <tlhelp32.h>
// Hardware write-watch (DR0, 8 bytes) on every thread of the process except the caller.
static void set_watch(void *addr) {
    g_watch = addr;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    DWORD pid = GetCurrentProcessId(), me = GetCurrentThreadId(); int n = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT c; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = (DWORD64)addr;
            c.Dr7 = (c.Dr7 & ~0xF0003ULL) | 1 | (1ULL << 16) | (3ULL << 18);  // L0, write, 8 bytes
            if (SetThreadContext(t, &c)) n++;
        }
        ResumeThread(t); CloseHandle(t);
    }
    CloseHandle(snap);
    f17_log("write-watch on %p set in %d threads", addr, n);
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (g_guardPage) {
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters > 1 &&
            ep->ExceptionRecord->ExceptionInformation[0] == 1) {
            BYTE *a = (BYTE *)ep->ExceptionRecord->ExceptionInformation[1];
            if (a >= g_guardPage && a < g_guardPage + 0x1000) {
                BYTE *ip = (BYTE *)ep->ExceptionRecord->ExceptionAddress;
                static LONG gn;
                if (a >= g_guardLo && a < g_guardHi && InterlockedIncrement(&gn) <= 40) {
                    unsigned long long *sp = (unsigned long long *)ep->ContextRecord->Rsp; char st[300]; int k = 0;
                    for (int q = 0; q < 48 && k < 260; q++) { BYTE *v = (BYTE *)sp[q]; if (v > g_base + 0x50ed000 && v < g_base + 0x1133a000) k += sprintf(st + k, " %llx", (unsigned long long)(v - g_base)); }
                    f17_log("GUARD write +0x%llx by exe+%llx tid %lu rax=%llx rcx=%llx rdx=%llx r8=%llx |%s", (unsigned long long)(a - (g_guardLo - 0x5B8)),
                            (unsigned long long)(ip - g_base), GetCurrentThreadId(), ep->ContextRecord->Rax, ep->ContextRecord->Rcx, ep->ContextRecord->Rdx, ep->ContextRecord->R8, st);
                }
                DWORD op; VirtualProtect(g_guardPage, 0x1000, PAGE_READWRITE, &op);
                g_reprot = 1; ep->ContextRecord->EFlags |= 0x100;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        if (code == EXCEPTION_SINGLE_STEP && g_reprot && (ep->ContextRecord->Dr6 & 0x4000 || !(ep->ContextRecord->Dr6 & 0xF))) {
            DWORD op; g_reprot = 0; VirtualProtect(g_guardPage, 0x1000, PAGE_READONLY, &op);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code == EXCEPTION_SINGLE_STEP && g_watch && (ep->ContextRecord->Dr6 & 1)) {
        BYTE *ip = (BYTE *)ep->ExceptionRecord->ExceptionAddress;
        static LONG wn;
        static int last = 0x7fffffff; int now = *(int *)g_watch;
        if (now != last && InterlockedIncrement(&wn) <= 30) {
            last = now;
            unsigned long long *sp = (unsigned long long *)ep->ContextRecord->Rsp; char st[400]; int k = 0;
            for (int q = 0; q < 64 && k < 360; q++) { BYTE *v = (BYTE *)sp[q]; if (v > g_base + 0x50ed000 && v < g_base + 0x1133a000) k += sprintf(st + k, " %llx", (unsigned long long)(v - g_base)); }
            f17_log("WATCH %p now %d by exe+%llx rcx=%llx rdx=%llx r8=%llx r9=%llx |%s", g_watch, now,
                    (unsigned long long)(ip - g_base), ep->ContextRecord->Rcx, ep->ContextRecord->Rdx, ep->ContextRecord->R8, ep->ContextRecord->R9, st);
        }
        ep->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000409 && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    static LONG n;
    if (InterlockedIncrement(&n) > 6) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = ep->ContextRecord;
    BYTE *ip = (BYTE *)ep->ExceptionRecord->ExceptionAddress;
    f17_log("EXCEPTION %08lx at %p (exe+%llx) addr %p | rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx r8=%llx r14=%llx r15=%llx",
            code, ip, (unsigned long long)(ip - g_base),
            ep->ExceptionRecord->NumberParameters > 1 ? (void *)ep->ExceptionRecord->ExceptionInformation[1] : 0,
            c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->R8, c->R14, c->R15);
    unsigned long long *sp = (unsigned long long *)c->Rsp;
    char line[700]; int k = 0;
    for (int i = 0; i < 48 && k < 650; i++) {
        BYTE *v = (BYTE *)sp[i];
        if (v >= g_base && v < g_base + 0x11359000) k += sprintf(line + k, " exe+%llx", (unsigned long long)(v - g_base));
    }
    f17_log("   stack code ptrs:%s", line);
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r) {
    (void)r;
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_logcs);
        char path[MAX_PATH];
        GetModuleFileNameA(h, path, MAX_PATH);
        char *s = strrchr(path, '\\');
        if (s) strcpy(s + 1, "F17_8.log");
        g_logf = fopen(path, "w");
        g_base = (BYTE *)GetModuleHandleW(NULL);
        AddVectoredExceptionHandler(1, veh);
        read_config();
        GetModuleFileNameA(h, path, MAX_PATH);
        f17_log("F17_8 loaded as %s, max players %d", path, g_players);
        hj_pads_start(f17_log);
        g_inited = 1;
        CloseHandle(CreateThread(0, 0, init_thread, 0, 0, 0));
        if (GetPrivateProfileIntA("F17_8", "Probe", 0, g_ini)) CloseHandle(CreateThread(0, 0, probe_thread, 0, 0, 0));
    }
    return TRUE;
}
